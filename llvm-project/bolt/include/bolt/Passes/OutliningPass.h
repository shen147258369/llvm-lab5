//===- bolt/Passes/OutliningPass.h - Post-Link Outlining Pass ---*- C++ -*-===//
//
// Lab5: simplified post-link outlining 
//
//===----------------------------------------------------------------------===//

#ifndef BOLT_PASSES_OUTLININGPASS_H
#define BOLT_PASSES_OUTLININGPASS_H

#include "bolt/Passes/BinaryPasses.h"

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/MC/MCRegisterInfo.h"
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace llvm {
class MCInst;
} // namespace llvm

namespace llvm {
namespace bolt {

class BinaryBasicBlock;
class BinaryContext;
class BinaryFunction;

/// A simplified post-link outliner for Lab5 (AArch64).
class OutliningPass : public BinaryFunctionPass {
public:
  explicit OutliningPass(const cl::opt<bool> &PrintPass)
      : BinaryFunctionPass(PrintPass) {}

  const char *getName() const override { return "lab5-outlining"; }

  /// Run pass on all functions.
  Error runOnFunctions(BinaryContext &BC) override;

  /// BOLT pipeline uses this to filter functions.
  bool shouldOptimize(const BinaryFunction &BF) const override;

private:
  struct SequenceLocation {
    BinaryFunction *BF{nullptr};
    BinaryBasicBlock *BB{nullptr};
    unsigned StartIdx{0};

    SequenceLocation() = default;
    SequenceLocation(BinaryFunction *F, BinaryBasicBlock *B, unsigned S)
        : BF(F), BB(B), StartIdx(S) {}
  };

  struct SequenceCandidate {
    uint64_t Hash{0};
    std::vector<llvm::MCInst> Instructions;
    llvm::SmallVector<SequenceLocation, 8> Locations;
  };

  // --- Stats ---
  uint64_t NumSequencesFound{0};
  uint64_t NumSequencesOutlined{0};
  uint64_t NumInstructionsOutlined{0};
  uint64_t CodeSizeReduction{0};
  uint64_t OutlineFunctionCounter{1};

  // Hash -> candidate.
  std::unordered_map<uint64_t, SequenceCandidate> SequenceMap;

  // Keep created outlined functions alive for the duration of the pass.
  std::vector<BinaryFunction *> CreatedOutlineFunctions;

  // --- Core helpers ---
  bool isSafeToOutlineInst(const llvm::MCInst &Inst,
                           const BinaryContext &BC) const;

  uint64_t computeSequenceHash(llvm::ArrayRef<llvm::MCInst> Insts) const;

  bool areSequencesIdentical(llvm::ArrayRef<llvm::MCInst> A,
                             llvm::ArrayRef<llvm::MCInst> B,
                             const BinaryContext &BC) const;

  void findCandidatesInFunction(BinaryFunction &BF);

  bool shouldOutlineSequence(const SequenceCandidate &C,
                             const BinaryContext &BC) const;

  BinaryFunction *createOutlineFunction(BinaryContext &BC,
                                        const SequenceCandidate &C);

  Error replaceSequenceWithCall(BinaryFunction &BF, BinaryBasicBlock &BB,
                                unsigned StartIdx, unsigned Length,
                                BinaryFunction *OutlineFunc);

  Error runOneRound(BinaryContext &BC, llvm::ArrayRef<BinaryFunction *> OnlyThese,
                    unsigned Round, unsigned MaxR);

  bool isHotFunction(const BinaryFunction &BF) const;
};

} // namespace bolt
} // namespace llvm

#endif // BOLT_PASSES_OUTLININGPASS_H
