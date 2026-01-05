# Lab5 测试使用说明

## 测试程序

- **basicmath**
- **blowfish**
- **lame**
- **typeset**

## 已编译的 LLVM-BOLT 可执行文件位于：
```
~/LLVM/llvm-project/build-lab5/bin/llvm-bolt
```

## 测试命令

### 0. 编译

```bash
cd ~/LLVM/llvm-project/build-lab5
ninja -j1 llvm-bolt
```

### 1. basicmath 测试

```bash
cd ~/LLVM/Lab5-test/basicmath
chmod +x runme_large.sh
rm -f basicmath_large.bolt bolt_basicmath.log output_large.bolt.txt

~/LLVM/llvm-project/build-lab5/bin/llvm-bolt ./basicmath_large -o basicmath_large.bolt \
  --relocs --no-huge-pages \
  --align-text=1 --use-old-text \
  --align-functions=1 --align-functions-max-bytes=0 \
  --align-blocks=0 --use-compact-aligner \
  -outline -outline-min-length=6 -outline-max-length=12 -outline-min-occurrences=2 \
  2>&1 | tee bolt_basicmath.log

./basicmath_large.bolt > output_large.bolt.txt
diff -q output/output_large.txt output_large.bolt.txt && echo "basicmath OK"

size -A basicmath_large.bolt | grep text
```
得到

```bash
basicmath OK
.bolt.org.text           0     2112
.text                16376     2112
```
![basicmath](basic.png)

### 2. blowfish 测试

```bash
cd ~/LLVM/Lab5-test/blowfish
chmod +x runme_large.sh
rm -f bf.bolt bolt_bf.log

~/LLVM/llvm-project/build-lab5/bin/llvm-bolt ./bf -o bf.bolt \
  --relocs --no-huge-pages --align-text=1 --align-functions=1 --align-functions-max-bytes=0 \
  --align-blocks=0 --use-compact-aligner --use-old-text \
  -outline 2>&1 | tee bolt_bf.log

./bf.bolt e input_large.asc bolt.enc 1234567890abcdeffedcba0987654321
./bf.bolt d bolt.enc bolt.asc 1234567890abcdeffedcba0987654321
diff -q output/output_large.enc bolt.enc && echo "enc OK"
diff -q output/output_large.asc bolt.asc && echo "asc OK"

size -A bf.bolt | grep text
```
得到
```bash
enc OK
asc OK
.bolt.org.text               0     2240
.text                     3292     2240
.text.injected             128     5532
```
![blowfish](bf.png)

### 3. lame 测试

```bash
cd ~/LLVM/Lab5-test/lame
chmod +x runme_large.sh
rm -f lame.bolt bolt_lame.log output_large.bolt.mp3

~/LLVM/llvm-project/build-lab5/bin/llvm-bolt ./lame -o lame.bolt \
  --relocs --no-huge-pages \
  --align-text=1 --use-old-text \
  --align-functions=1 --align-functions-max-bytes=0 \
  --align-blocks=0 --use-compact-aligner \
  -outline \
  -outline-min-length=3 \
  -outline-max-length=12 \
  -outline-min-occurrences=2 2>&1 | tee bolt_lame.log

./lame.bolt large.wav output_large.bolt.mp3
diff -q output/output_large.mp3 output_large.bolt.mp3 && echo "lame OK"

size -A lame.bolt | grep text
```

得到
```bash
lame OK
.bolt.org.text                0    12288
.text                     85672    12288
.text.injected             1096    97960
```

![lame1](lame1.png)
![lame2](lame2.png)

### 4. typeset 测试

```bash
cd ~/LLVM/Lab5-test/typeset

chmod +x run_time.sh
./run_time.sh > original_time.log 2>&1

sed 's|./lout-3.24/lout|./typeset.bolt|g' run_time.sh > run_time_bolt.sh
chmod +x run_time_bolt.sh
./run_time_bolt.sh > optimized_time.log 2>&1

echo “before:”
tail -1 original_time.log
echo “after:”
tail -1 optimized_time.log
```
得到
```bash
“before:”
Done. Total time: 1167 ms (~1 s)
“after:”
Done. Total time: 1163 ms (~1 s)
```
![ty1](ty1.png)


```bash
cd ~/LLVM/Lab5-test/typeset

chmod +x lout-3.24/lout
ln -sf lout-3.24/lout typeset 2>/dev/null || true
rm -f typeset.bolt bolt_typeset.log output_large.bolt.ps

~/LLVM/llvm-project/build-lab5/bin/llvm-bolt ./typeset -o typeset.bolt \
  --relocs --no-huge-pages \
  --align-text=1 --use-old-text \
  --align-functions=1 --align-functions-max-bytes=0 \
  --align-blocks=0 --use-compact-aligner \
  -outline \
  -outline-min-length=3 \
  -outline-max-length=12 \
  -outline-min-occurrences=2 2>&1 | tee bolt_typeset.log

./typeset.bolt -I lout-3.24/include -D lout-3.24/data -F lout-3.24/font -C lout-3.24/maps -H lout-3.24/hyph large.lout > output_large.bolt.ps
diff -q output/output_large.ps output_large.bolt.ps && echo "typeset OK" 

size -A typeset.bolt | grep text
```

得到
```bash
.bolt.org.text                0    25024
.text                    374212    25024
.text.injected            13624   399236
```

![ty2](ty2.png)



## 说明

- 所有测试都会先清理之前的输出文件
- 使用 `chmod +x runme_large.sh` 确保脚本有执行权限
- BOLT 优化后的二进制文件会添加 `.bolt` 后缀
- 使用 `diff` 命令验证优化后的程序输出是否正确
- 使用 `size -A` 命令查看优化后的代码段大小，用于评估优化效果
- 所有 BOLT 优化过程的日志都会保存到对应的 `.log` 文件中

## 参数说明

- `--relocs`: 保留重定位信息
- `--no-huge-pages`: 不使用大页
- `--align-text=1`: 文本段对齐
- `--use-old-text`: 使用旧的文本段处理方式
- `--align-functions=1`: 函数对齐方式
- `--align-functions-max-bytes=0`: 函数对齐最大字节数
- `--align-blocks=0`: 基本块对齐
- `--use-compact-aligner`: 使用紧凑对齐器
- `-outline`: 启用 outlining 优化
- `-outline-min-length=3`: 最小指令序列长度
- `-outline-max-length=12`: 最大指令序列长度
- `-outline-min-occurrences=2`: 最小出现次数

## GitHub链接
https://github.com/shen147258369/llvm-lab5.git
