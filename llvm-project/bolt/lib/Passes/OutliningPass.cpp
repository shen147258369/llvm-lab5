//===- bolt/Passes/OutliningPass.cpp - Post-Link Outlining Pass -----------===//
//
// Lab5: simplified post-link outlining (AArch64)
//
//===----------------------------------------------------------------------===//

#include "bolt/Passes/OutliningPass.h"

#include "bolt/Core/BinaryBasicBlock.h"
#include "bolt/Core/BinaryContext.h"
#include "bolt/Core/BinaryFunction.h"
#include "bolt/Core/MCPlusBuilder.h"
#include "bolt/Utils/CommandLineOpts.h"

#include "llvm/ADT/Hashing.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/MC/MCExpr.h"
#include "llvm/MC/MCInstrDesc.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/FormatVariadic.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#define DEBUG_TYPE "bolt-outlining"

using namespace llvm;
using namespace llvm::bolt;

namespace opts {
extern cl::OptionCategory BoltOptCategory;

cl::opt<bool>
EnableOutlining("outline",
                cl::desc("enable post-link outlining optimization (Lab5)"),
                cl::init(false), cl::cat(BoltOptCategory));

cl::opt<bool>
AvoidPCRel("outline-avoid-pcrel",
           cl::desc("avoid outlining sequences with Expr operands / ADR/ADRP-like"),
           cl::init(true), cl::cat(BoltOptCategory));

// 你可以根据测试集调：basicmath/bf/lame/typeset
cl::opt<unsigned>
MinSequenceLen("outline-min-length",
               cl::desc("minimum instruction sequence length for outlining"),
               cl::init(8), cl::cat(BoltOptCategory));

cl::opt<unsigned>
MaxSequenceLen("outline-max-length",
               cl::desc("maximum instruction sequence length for outlining"),
               cl::init(64), cl::cat(BoltOptCategory));

cl::opt<unsigned>
MinOccurrences("outline-min-occurrences",
               cl::desc("minimum occurrences to outline a sequence"),
               cl::init(2), cl::cat(BoltOptCategory));

cl::opt<unsigned>
MaxCandidatesPerBB("outline-max-candidates-per-bb",
                   cl::desc("cap candidates per basic block (compile-time control)"),
                   cl::init(1500), cl::cat(BoltOptCategory));

cl::opt<unsigned>
MaxReplacementsPerSeq("outline-max-replacements-per-seq",
                      cl::desc("max replacements per outlined sequence"),
                      cl::init(200), cl::cat(BoltOptCategory));

cl::opt<unsigned>
MaxReplacementsPerFunction("outline-max-replacements-per-function",
                           cl::desc("max replacements per function"),
                           cl::init(3000), cl::cat(BoltOptCategory));

cl::opt<unsigned>
MaxReplacementsPerBBTotal("outline-max-replacements-per-bb-total",
                          cl::desc("max total replacements per basic block"),
                          cl::init(2500), cl::cat(BoltOptCategory));

cl::opt<unsigned>
MaxRounds("outline-max-rounds",
          cl::desc("maximum outlining rounds (nested outlining)"),
          cl::init(2), cl::cat(BoltOptCategory));

} // namespace opts

// 不依赖 AArch64
static inline std::string toUpperCopy(StringRef S) {
  std::string R;
  R.reserve(S.size());
  for (char C : S)
    R.push_back((char)std::toupper((unsigned char)C));
  return R;
}

static MCInst cloneStrippedInst(const MCInst &In) {
  MCInst Out;
  Out.setOpcode(In.getOpcode());
  for (unsigned I = 0; I < In.getNumOperands(); ++I)
    Out.addOperand(In.getOperand(I));
  Out.setLoc(SMLoc());
  Out.setFlags(0);
  return Out;
}

static MCPhysReg findRegByName(const MCRegisterInfo *MRI, StringRef Name) {
  if (!MRI)
    return 0;
  const unsigned N = MRI->getNumRegs();
  for (unsigned R = 1; R < N; ++R) {
    StringRef RN = MRI->getName(R);
    if (RN.equals_insensitive(Name))
      return (MCPhysReg)R;
  }
  return 0;
}

static MCPhysReg findSP(const MCRegisterInfo *MRI) {
  if (!MRI) return 0;
  if (MCPhysReg R = findRegByName(MRI, "SP"))  return R;
  if (MCPhysReg R = findRegByName(MRI, "sp"))  return R;
  return 0;
}

static MCPhysReg findFP(const MCRegisterInfo *MRI) {
  if (!MRI) return 0;
  if (MCPhysReg R = findRegByName(MRI, "FP"))  return R;
  if (MCPhysReg R = findRegByName(MRI, "fp"))  return R;
  if (MCPhysReg R = findRegByName(MRI, "x29")) return R;
  if (MCPhysReg R = findRegByName(MRI, "X29")) return R;
  return 0;
}

static MCPhysReg findLR(const MCRegisterInfo *MRI) {
  if (!MRI) return 0;
  if (MCPhysReg R = findRegByName(MRI, "LR"))  return R;
  if (MCPhysReg R = findRegByName(MRI, "lr"))  return R;
  if (MCPhysReg R = findRegByName(MRI, "x30")) return R;
  if (MCPhysReg R = findRegByName(MRI, "X30")) return R;
  return 0;
}

static bool instMentionsReg(const MCInst &Inst, unsigned Reg) {
  if (!Reg) return false;
  for (unsigned I = 0; I < Inst.getNumOperands(); ++I) {
    const MCOperand &Op = Inst.getOperand(I);
    if (Op.isReg() && Op.getReg() == Reg)
      return true;
  }
  return false;
}

static inline bool Overlaps(unsigned A0, unsigned A1, unsigned B0, unsigned B1) {
  return !(A1 <= B0 || B1 <= A0);
}

static int findOpcodeByName(const MCInstrInfo *MII, StringRef Wanted) {
  if (!MII)
    return -1;
  const std::string W = toUpperCopy(Wanted);
  const unsigned N = MII->getNumOpcodes();
  for (unsigned Opc = 0; Opc < N; ++Opc) {
    StringRef Name = MII->getName(Opc);
    if (Name.empty())
      continue;
    if (toUpperCopy(Name) == W)
      return (int)Opc;
  }
  return -1;
}

static unsigned findFirstTerminatorIndex(const BinaryContext &BC,
                                        const BinaryBasicBlock &BB) {
  if (!BC.MII)
    return BB.size();
  unsigned Idx = 0;
  for (const MCInst &I : BB) {
    const MCInstrDesc &D = BC.MII->get(I.getOpcode());
    if (D.isTerminator() || D.isBarrier() || D.isReturn() || D.isCall() ||
        D.isBranch())
      return Idx;
    ++Idx;
  }
  return BB.size();
}

// stp x29, x30, [sp, #-16]!
static bool buildSTPXpre_FP_LR(MCInst &Out, const BinaryContext &BC,
                              MCPhysReg SP, MCPhysReg FP, MCPhysReg LR) {
  int Opc = findOpcodeByName(BC.MII.get(), "STPXpre");
  if (Opc < 0) return false;
  Out.clear();
  Out.setOpcode((unsigned)Opc);
  Out.addOperand(MCOperand::createReg(SP)); // writeback
  Out.addOperand(MCOperand::createReg(FP));
  Out.addOperand(MCOperand::createReg(LR));
  Out.addOperand(MCOperand::createReg(SP)); // base
  Out.addOperand(MCOperand::createImm(-2)); // -16 bytes
  Out.setLoc(SMLoc());
  Out.setFlags(0);
  return true;
}

// ldp x29, x30, [sp], #16
static bool buildLDPXpost_FP_LR(MCInst &Out, const BinaryContext &BC,
                               MCPhysReg SP, MCPhysReg FP, MCPhysReg LR) {
  int Opc = findOpcodeByName(BC.MII.get(), "LDPXpost");
  if (Opc < 0) return false;
  Out.clear();
  Out.setOpcode((unsigned)Opc);
  Out.addOperand(MCOperand::createReg(SP)); // writeback
  Out.addOperand(MCOperand::createReg(FP));
  Out.addOperand(MCOperand::createReg(LR));
  Out.addOperand(MCOperand::createReg(SP)); // base
  Out.addOperand(MCOperand::createImm(2));  // +16 bytes
  Out.setLoc(SMLoc());
  Out.setFlags(0);
  return true;
}

static bool shouldSaveLR(const BinaryFunction *Function,
                             const BinaryBasicBlock *BB,
                             unsigned StartIndex,
                             const BinaryContext &BC) {
  if (!BC.isAArch64() || !BC.MIB || !BC.MRI)
    return true;

  const MCPhysReg LR = findLR(BC.MRI.get());
  if (!LR)
    return true;

  auto isLRMentioned = [&](const MCInst &I) -> bool {
    for (unsigned j = 0; j < I.getNumOperands(); ++j) {
      const MCOperand &Op = I.getOperand(j);
      if (Op.isReg() && Op.getReg() == (unsigned)LR)
        return true;
    }
    return false;
  };

  bool LRSaved = false;
  bool FoundStatus = false;

  if (StartIndex > 0) {
    auto It = BB->begin();
    std::advance(It, StartIndex - 1);
    while (true) {
      const MCInst &Inst = *It;

      if (isLRMentioned(Inst)) {
        if (BC.MIB->mayLoad(Inst)) {
          LRSaved = false;
          FoundStatus = true;
          break;
        }
        if (BC.MIB->mayStore(Inst)) {
          LRSaved = true;
          FoundStatus = true;
          break;
        }
      }

      if (It == BB->begin())
        break;
      --It;
    }
  }

  if (!FoundStatus && Function && !Function->empty()) {
    const BinaryBasicBlock &EntryBB = *Function->begin();
    for (const MCInst &Inst : EntryBB) {
      if (!BC.MIB->mayStore(Inst))
        continue;
      if (isLRMentioned(Inst)) {
        LRSaved = true;
        FoundStatus = true;
        break;
      }
    }
  }

  return !LRSaved;
}

// OutliningPass methods
bool OutliningPass::shouldOptimize(const BinaryFunction &BF) const {
  if (BF.hasUnknownControlFlow())
    return false;
  if (BF.isPseudo() || BF.isFolded())
    return false;
  return BinaryFunctionPass::shouldOptimize(BF);
}

bool OutliningPass::isHotFunction(const BinaryFunction &BF) const {
  // 可选是否hot/cold
  (void)BF;
  return false;
}

bool OutliningPass::isSafeToOutlineInst(const MCInst &Inst,
                                        const BinaryContext &BC) const {
  if (!BC.isAArch64() || !BC.MIB || !BC.MII || !BC.MRI)
    return false;

  if (BC.MIB->isCFI(Inst))
    return false;

  const MCInstrDesc &D = BC.MII->get(Inst.getOpcode());
  if (D.isTerminator() || D.isBarrier() || D.isBranch() || D.isReturn())
    return false;

  // 不外联 call
  if (D.isCall() || BC.MIB->isCall(Inst))
    return false;

  // 不要操作数里出现子指令
  for (unsigned I = 0; I < Inst.getNumOperands(); ++I)
    if (Inst.getOperand(I).isInst())
      return false;

  const MCPhysReg SP = findSP(BC.MRI.get());
  const MCPhysReg FP = findFP(BC.MRI.get());
  const MCPhysReg LR = findLR(BC.MRI.get());

  // 不要碰到 SP/FP/LR
  if (SP && instMentionsReg(Inst, SP)) return false;
  if (FP && instMentionsReg(Inst, FP)) return false;
  if (LR && instMentionsReg(Inst, LR)) return false;

  // 默认保守
  if (opts::AvoidPCRel) {
    for (unsigned I = 0; I < Inst.getNumOperands(); ++I)
      if (Inst.getOperand(I).isExpr())
        return false;

    StringRef Name = BC.MII->getName(Inst.getOpcode());
    if (Name.starts_with_insensitive("ADR") || Name.starts_with_insensitive("ADRP"))
      return false;
  }

  return true;
}

uint64_t OutliningPass::computeSequenceHash(ArrayRef<MCInst> Insts) const {
  uint64_t H = 0;
  for (const MCInst &Inst : Insts) {
    H = hash_combine(H, Inst.getOpcode());
    for (unsigned I = 0; I < Inst.getNumOperands(); ++I) {
      const MCOperand &Op = Inst.getOperand(I);
      if (Op.isReg())
        H = hash_combine(H, Op.getReg());
      else if (Op.isImm())
        H = hash_combine(H, (int64_t)Op.getImm());
      else if (Op.isSFPImm()) {
        double Val = Op.getSFPImm();
        int64_t ValInt = 0;
        std::memcpy(&ValInt, &Val, sizeof(double));
        H = hash_combine(H, ValInt);
      } else if (Op.isExpr())
        H = hash_combine(H, (int64_t)0xE);
      else
        H = hash_combine(H, (int64_t)0xF);
    }
  }
  return H;
}

bool OutliningPass::areSequencesIdentical(ArrayRef<MCInst> A,
                                          ArrayRef<MCInst> B,
                                          const BinaryContext &BC) const {
  (void)BC;
  if (A.size() != B.size())
    return false;
  for (size_t I = 0; I < A.size(); ++I) {
    const MCInst &IA = A[I];
    const MCInst &IB = B[I];
    if (IA.getOpcode() != IB.getOpcode())
      return false;
    if (IA.getNumOperands() != IB.getNumOperands())
      return false;

    for (unsigned J = 0; J < IA.getNumOperands(); ++J) {
      const MCOperand &OA = IA.getOperand(J);
      const MCOperand &OB = IB.getOperand(J);

      if (OA.isExpr() || OB.isExpr()) {
        if (!(OA.isExpr() && OB.isExpr()))
          return false;
        continue;
      }

      if (OA.isReg() != OB.isReg() || OA.isImm() != OB.isImm() ||
          OA.isSFPImm() != OB.isSFPImm() || OA.isInst() != OB.isInst())
        return false;

      if (OA.isReg() && OA.getReg() != OB.getReg())
        return false;
      if (OA.isImm() && OA.getImm() != OB.getImm())
        return false;
      if (OA.isSFPImm() && OA.getSFPImm() != OB.getSFPImm())
        return false;
      if (OA.isInst())
        return false;
    }
  }
  return true;
}

void OutliningPass::findCandidatesInFunction(BinaryFunction &BF) {
  if (BF.getState() != BinaryFunction::State::CFG)
    return;

  BinaryContext &BC = BF.getBinaryContext();

  for (BinaryBasicBlock *BB : BF.getLayout().blocks()) {
    if (!BB || BB->empty())
      continue;

    const unsigned TermIdx = findFirstTerminatorIndex(BC, *BB);
    if (TermIdx < (unsigned)opts::MinSequenceLen)
      continue;

    struct InstWithIndex { MCInst Inst; unsigned OrigIdx; };
    SmallVector<InstWithIndex, 128> V;
    V.reserve(BB->size());

    unsigned Orig = 0;
    for (const MCInst &I : *BB) {
      if (Orig >= TermIdx)
        break;
      if (!(BC.MIB && BC.MIB->isCFI(I)))
        V.push_back({I, Orig});
      ++Orig;
    }

    const unsigned N = (unsigned)V.size();
    if (N < (unsigned)opts::MinSequenceLen)
      continue;

    const unsigned MaxLen = std::min<unsigned>((unsigned)opts::MaxSequenceLen, N);

    unsigned CandidatesInThisBB = 0;

    for (unsigned Len = (unsigned)opts::MinSequenceLen; Len <= MaxLen; ++Len) {
      for (unsigned Start = 0; Start + Len <= N; ++Start) {
        if (CandidatesInThisBB >= opts::MaxCandidatesPerBB)
          break;

        const unsigned OrigStart = V[Start].OrigIdx;

        bool Contig = true;
        for (unsigned K = 0; K < Len; ++K) {
          if (V[Start + K].OrigIdx != OrigStart + K) {
            Contig = false;
            break;
          }
        }
        if (!Contig)
          continue;

        SmallVector<MCInst, 64> Seq;
        Seq.reserve(Len);

        bool Skip = false;
        for (unsigned K = 0; K < Len; ++K) {
          const MCInst &Inst = V[Start + K].Inst;
          if (!isSafeToOutlineInst(Inst, BC)) {
            Skip = true;
            break;
          }
          Seq.push_back(cloneStrippedInst(Inst));
        }
        if (Skip)
          continue;

        const uint64_t Hash = computeSequenceHash(Seq);
        auto It = SequenceMap.find(Hash);
        if (It != SequenceMap.end()) {
          if (areSequencesIdentical(Seq, It->second.Instructions, BC)) {
            It->second.Locations.emplace_back(&BF, BB, OrigStart);
          }
        } else {
          SequenceCandidate C;
          C.Hash = Hash;
          C.Instructions.assign(Seq.begin(), Seq.end());
          C.Locations.emplace_back(&BF, BB, OrigStart);
          SequenceMap.emplace(Hash, std::move(C));
          NumSequencesFound++;
        }

        CandidatesInThisBB++;
      }
      if (CandidatesInThisBB >= opts::MaxCandidatesPerBB)
        break;
    }
  }
}

bool OutliningPass::shouldOutlineSequence(const SequenceCandidate &C,
                                         const BinaryContext &BC) const {
  const uint64_t Occ = (uint64_t)C.Locations.size();
  if (Occ < (uint64_t)opts::MinOccurrences)
    return false;

  const uint64_t LenInsts = (uint64_t)C.Instructions.size();
  if (LenInsts < (uint64_t)opts::MinSequenceLen ||
      LenInsts > (uint64_t)opts::MaxSequenceLen)
    return false;

  const int64_t LenB = (int64_t)LenInsts * 4;

  int64_t CallOverhead = 0;
  for (const auto &Loc : C.Locations) {
    if (!Loc.BF || !Loc.BB) {
      CallOverhead += 12;
      continue;
    }
    bool SaveLR = shouldSaveLR(Loc.BF, Loc.BB, Loc.StartIdx, BC);
    CallOverhead += (SaveLR ? 12 : 4);
  }

  const int64_t Savings = (int64_t)Occ * LenB - (LenB + 12 + CallOverhead);
  return Savings > 0;
}

BinaryFunction *OutliningPass::createOutlineFunction(BinaryContext &BC,
                                                     const SequenceCandidate &C) {
  std::string Name =
      formatv("OUTLINED_FUNC_{0}", OutlineFunctionCounter++).str();

  BinaryFunction *OF = BC.createInjectedBinaryFunction(Name, /*IsSplit=*/false);
  if (!OF) {
    BC.errs() << "BOLT-WARNING: Failed to create outline function " << Name << "\n";
    return nullptr;
  }

  if (!BC.isAArch64() || !BC.MIB || !BC.MII || !BC.MRI) {
    BC.errs() << "BOLT-WARNING: Outlining requires AArch64 MC layer\n";
    return nullptr;
  }

  const MCPhysReg SP = findSP(BC.MRI.get());
  const MCPhysReg FP = findFP(BC.MRI.get());
  const MCPhysReg LR = findLR(BC.MRI.get());
  if (!SP || !FP || !LR)
    return nullptr;

  MCSymbol *BBLabel = BC.Ctx->createTempSymbol("outline_bb");
  BinaryBasicBlock *BB = OF->addBasicBlock(BBLabel);
  if (!BB)
    return nullptr;

  MCInst Pro;
  if (!buildSTPXpre_FP_LR(Pro, BC, SP, FP, LR))
    return nullptr;
  BB->addInstruction(Pro);

  for (const MCInst &Inst : C.Instructions)
    BB->addInstruction(Inst);

  MCInst Epi;
  if (!buildLDPXpost_FP_LR(Epi, BC, SP, FP, LR))
    return nullptr;
  BB->addInstruction(Epi);

  MCInst Ret;
  BC.MIB->createReturn(Ret);
  BB->addInstruction(Ret);

  OF->updateState(BinaryFunction::State::CFG);
  CreatedOutlineFunctions.push_back(OF);
  return OF;
}

static bool windowMatchesCandidateStrict(const BinaryContext &BC,
                                        const BinaryBasicBlock &BB,
                                        unsigned StartIdx,
                                        ArrayRef<MCInst> Cand) {
  if (BB.size() < StartIdx + Cand.size())
    return false;

  auto It = BB.begin();
  std::advance(It, StartIdx);

  for (unsigned I = 0; I < Cand.size(); ++I) {
    if (It == BB.end())
      return false;
    if (BC.MIB && BC.MIB->isCFI(*It))
      return false;

    const MCInst Cur = cloneStrippedInst(*It);
    const MCInst &Ref = Cand[I];

    if (Cur.getOpcode() != Ref.getOpcode())
      return false;
    if (Cur.getNumOperands() != Ref.getNumOperands())
      return false;

    for (unsigned J = 0; J < Cur.getNumOperands(); ++J) {
      const MCOperand &OA = Cur.getOperand(J);
      const MCOperand &OB = Ref.getOperand(J);

      if (OA.isExpr() || OB.isExpr()) {
        if (!(OA.isExpr() && OB.isExpr()))
          return false;
        continue;
      }

      if (OA.isReg() != OB.isReg() || OA.isImm() != OB.isImm() ||
          OA.isSFPImm() != OB.isSFPImm() || OA.isInst() != OB.isInst())
        return false;

      if (OA.isReg() && OA.getReg() != OB.getReg())
        return false;
      if (OA.isImm() && OA.getImm() != OB.getImm())
        return false;
      if (OA.isSFPImm() && OA.getSFPImm() != OB.getSFPImm())
        return false;
      if (OA.isInst())
        return false;
    }

    ++It;
  }

  return true;
}

Error OutliningPass::replaceSequenceWithCall(BinaryFunction &BF,
                                             BinaryBasicBlock &BB,
                                             unsigned StartIdx, unsigned Length,
                                             BinaryFunction *OutlineFunc) {
  BinaryContext &BC = BF.getBinaryContext();
  if (!BC.isAArch64() || !BC.MII || !BC.MIB || !BC.MRI)
    return Error::success();

  const MCPhysReg SP = findSP(BC.MRI.get());
  const MCPhysReg FP = findFP(BC.MRI.get());
  const MCPhysReg LR = findLR(BC.MRI.get());
  if (!SP || !FP || !LR)
    return Error::success();

  if (BB.size() < StartIdx + Length)
    return Error::success();

  bool SaveLRshould = shouldSaveLR(&BF, &BB, StartIdx, BC);

  // 删除原序列
  for (unsigned i = 0; i < Length; ++i) {
    auto EraseIt = BB.begin();
    std::advance(EraseIt, StartIdx);
    if (EraseIt == BB.end())
      break;
    BB.eraseInstruction(EraseIt);
  }

  // 在 StartIdx 插入
  auto InsertIt = BB.begin();
  std::advance(InsertIt, StartIdx);

  if (SaveLRshould) {
    MCInst Pro;
    if (!buildSTPXpre_FP_LR(Pro, BC, SP, FP, LR))
      return Error::success();
    InsertIt = BB.insertInstruction(InsertIt, Pro);
    ++InsertIt;
  }

  MCInst Call;
  BC.MIB->createCall(Call, OutlineFunc->getSymbol(), BC.Ctx.get());
  Call.setLoc(SMLoc());
  Call.setFlags(0);
  InsertIt = BB.insertInstruction(InsertIt, Call);
  ++InsertIt;

  if (SaveLRshould) {
    MCInst Epi;
    if (!buildLDPXpost_FP_LR(Epi, BC, SP, FP, LR))
      return Error::success();
    InsertIt = BB.insertInstruction(InsertIt, Epi);
  }

  BF.setSimple(false);
  return Error::success();
}

Error OutliningPass::runOneRound(BinaryContext &BC,
                                 ArrayRef<BinaryFunction *> OnlyThese,
                                 unsigned Round, unsigned MaxR) {
  (void)Round;
  (void)MaxR;

  SequenceMap.clear();
  CreatedOutlineFunctions.clear();

  if (!OnlyThese.empty()) {
    for (BinaryFunction *BF : OnlyThese) {
      if (!BF || !shouldOptimize(*BF))
        continue;
      findCandidatesInFunction(*BF);
    }
  } else {
    for (auto &KV : BC.getBinaryFunctions()) {
      BinaryFunction &BF = KV.second;
      if (!shouldOptimize(BF))
        continue;
      findCandidatesInFunction(BF);
    }
  }

  struct Pick { SequenceCandidate *C; };
  std::vector<Pick> Picks;
  Picks.reserve(SequenceMap.size());

  for (auto &KV : SequenceMap) {
    SequenceCandidate &C = KV.second;
    if (shouldOutlineSequence(C, BC))
      Picks.push_back({&C});
  }

  if (Picks.empty())
    return Error::success();

  // 先外联多的
  std::sort(Picks.begin(), Picks.end(),
            [](const Pick &A, const Pick &B) {
              const uint64_t LA = A.C->Instructions.size();
              const uint64_t LB = B.C->Instructions.size();
              const uint64_t OA = A.C->Locations.size();
              const uint64_t OB = B.C->Locations.size();
              if (LA != LB) return LA > LB;
              return OA > OB;
            });

  std::unordered_map<BinaryBasicBlock *, std::vector<std::pair<unsigned, unsigned>>> UsedRanges;
  std::unordered_map<BinaryFunction *, unsigned> FuncReplCount;
  std::unordered_map<BinaryBasicBlock *, unsigned> BBReplCount;

  for (const Pick &P : Picks) {
    SequenceCandidate &C = *P.C;
    const unsigned Len = (unsigned)C.Instructions.size();

    SmallVector<SequenceLocation, 32> PlannedAll;
    PlannedAll.reserve(C.Locations.size());

    for (const auto &Loc : C.Locations) {
      BinaryFunction *BF = Loc.BF;
      BinaryBasicBlock *BB = Loc.BB;
      const unsigned Start = Loc.StartIdx;
      if (!BF || !BB) continue;

      if (FuncReplCount[BF] >= opts::MaxReplacementsPerFunction) continue;
      if (BBReplCount[BB] >= opts::MaxReplacementsPerBBTotal) continue;
      if (BB->size() < Start + Len) continue;

      const unsigned TermIdx = findFirstTerminatorIndex(BC, *BB);
      if (Start + Len > TermIdx) continue;

      if (!windowMatchesCandidateStrict(BC, *BB, Start, C.Instructions))
        continue;

      bool Bad = false;
      auto &Ranges = UsedRanges[BB];
      for (auto &R : Ranges) {
        if (Overlaps(Start, Start + Len, R.first, R.second)) {
          Bad = true; break;
        }
      }
      if (Bad) continue;

      PlannedAll.push_back(Loc);
      if (PlannedAll.size() >= std::max(2u, (unsigned)opts::MaxReplacementsPerSeq) * 4u)
        break;
    }

    if (PlannedAll.size() < 2)
      continue;

    std::sort(PlannedAll.begin(), PlannedAll.end(),
              [](const SequenceLocation &A, const SequenceLocation &B) {
                if (A.BB != B.BB) return A.BB < B.BB;
                return A.StartIdx > B.StartIdx;
              });

    SmallVector<SequenceLocation, 32> Planned;
    Planned.reserve(PlannedAll.size());
    std::unordered_map<BinaryBasicBlock *, std::vector<std::pair<unsigned, unsigned>>> LocalRanges;

    for (const auto &Loc : PlannedAll) {
      BinaryBasicBlock *BB = Loc.BB;
      const unsigned Start = Loc.StartIdx;
      bool Over = false;
      auto &LRs = LocalRanges[BB];
      for (auto &R : LRs) {
        if (Overlaps(Start, Start + Len, R.first, R.second)) {
          Over = true;
          break;
        }
      }
      if (Over)
        continue;

      Planned.push_back(Loc);
      LRs.push_back({Start, Start + Len});
      if (Planned.size() >= std::max(2u, (unsigned)opts::MaxReplacementsPerSeq))
        break;
    }

    if (Planned.size() < 2)
      continue;

    BinaryFunction *OF = createOutlineFunction(BC, C);
    if (!OF) continue;

    unsigned Applied = 0;
    int64_t CallOverheadApplied = 0;

    for (const auto &Loc : Planned) {
      BinaryFunction *BF = Loc.BF;
      BinaryBasicBlock *BB = Loc.BB;
      const unsigned Start = Loc.StartIdx;

      if (FuncReplCount[BF] >= opts::MaxReplacementsPerFunction) continue;
      if (BBReplCount[BB] >= opts::MaxReplacementsPerBBTotal) continue;
      if (BB->size() < Start + Len) continue;

      const unsigned TermIdx = findFirstTerminatorIndex(BC, *BB);
      if (Start + Len > TermIdx) continue;
      if (!windowMatchesCandidateStrict(BC, *BB, Start, C.Instructions))
        continue;

      bool SaveLR = shouldSaveLR(BF, BB, Start, BC);

      if (Error E = replaceSequenceWithCall(*BF, *BB, Start, Len, OF))
        return E;

      UsedRanges[BB].push_back({Start, Start + Len});
      FuncReplCount[BF]++;
      BBReplCount[BB]++;
      Applied++;
      NumInstructionsOutlined += Len;
      CallOverheadApplied += (SaveLR ? 12 : 4);
    }

    if (Applied >= 2) {
      NumSequencesOutlined++;
      int64_t Occ = (int64_t)Applied;
      int64_t LenB = (int64_t)Len * 4;
      int64_t Savings = Occ * LenB - (LenB + 12 + CallOverheadApplied);
      if (Savings > 0)
        CodeSizeReduction += (uint64_t)Savings;
    }
  }

  return Error::success();
}

Error OutliningPass::runOnFunctions(BinaryContext &BC) {
  if (!opts::EnableOutlining)
    return Error::success();

  if (!BC.isAArch64()) {
    BC.errs() << "BOLT-WARNING: Lab5 outlining pass only supports AArch64\n";
    return Error::success();
  }

  NumSequencesFound = 0;
  NumSequencesOutlined = 0;
  NumInstructionsOutlined = 0;
  CodeSizeReduction = 0;
  OutlineFunctionCounter = 1;

  BC.outs() << "BOLT-INFO: Starting Lab5 outlining pass\n";

  const unsigned MR = std::max(1u, (unsigned)opts::MaxRounds);
  for (unsigned Round = 0; Round < MR; ++Round) {
    uint64_t BeforeOutlined = NumSequencesOutlined;
    if (Error E = runOneRound(BC, {}, Round, MR))
      return E;
    if (NumSequencesOutlined == BeforeOutlined)
      break;
  }

  BC.outs() << "BOLT-INFO: Outlining statistics:\n";
  BC.outs() << "  Sequences found: " << NumSequencesFound << "\n";
  BC.outs() << "  Sequences outlined: " << NumSequencesOutlined << "\n";
  BC.outs() << "  Instructions outlined: " << NumInstructionsOutlined << "\n";
  BC.outs() << "  Estimated code size reduction: " << CodeSizeReduction << " bytes\n";
  return Error::success();
}
