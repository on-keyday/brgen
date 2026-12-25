#!/bin/bash
# Writes small files with the compilers and binutils here.
# usage: bash tool_make.sh <out dir>
set -e
out=$(realpath "$1"); t=$(mktemp -d); cd "$t"
printf 'int answer(void) { return 42; }\n' > a.c
printf 'int twice(int x) { return x * 2; }\n' > b.c
# ar archive of two text files, one of an odd length (deterministic: ar D)
gcc -Os -c a.c b.c
printf 'hello\n' > hello.txt
printf 'brgen!\n' > odd.txt
ar rcD "$out/two_texts.a" hello.txt odd.txt
# ELF relocatable object and a tiny static executable without libc
cp a.o "$out/answer.o"
printf 'void _start(void) { __asm__ volatile("mov $60, %%eax; xor %%edi, %%edi; syscall"); }\n' > s.c
gcc -Os -static -nostdlib -fno-asynchronous-unwind-tables -fno-pie -no-pie -Wl,--build-id=none -s -o tiny s.c
cp tiny "$out/exit0.elf"
# Java class
printf 'class Hi { int x = 1; static int add(int a, int b) { return a + b; } }\n' > Hi.java
javac -g:none Hi.java && cp Hi.class "$out/Hi.class"
# COFF object (x86-64 Windows target)
clang --target=x86_64-pc-windows-msvc -mno-incremental-linker-compatible -Os -c a.c -o a.obj && cp a.obj "$out/answer.obj"
# PE executable through lld-link
printf 'int mainCRTStartup(void) { return 0; }\n' > m.c
clang --target=x86_64-pc-windows-msvc -mno-incremental-linker-compatible -Os -c m.c -o m.obj
ld.lld -flavor link /brepro /nodefaultlib /entry:mainCRTStartup /subsystem:console /out:m.exe m.obj && cp m.exe "$out/ret0.exe"
# the same for 32-bit x86 (PE32)
clang --target=i686-pc-windows-msvc -mno-incremental-linker-compatible -Os -c m.c -o m32.obj
ld.lld -flavor link /brepro /nodefaultlib /machine:x86 /entry:mainCRTStartup /subsystem:console /out:m32.exe m32.obj && cp m32.exe "$out/ret0_32.exe"
# .BTF sections of clang -target bpfel and bpfeb -g: a struct with bit fields (kind_flag 1), an array,
# a function, and variables in two sections (VAR, DATASEC)
cat > btf.c <<'EOF'
struct flags { unsigned int a : 3; unsigned int b : 5; int c[4]; };
struct flags g_flags __attribute__((section(".data.mine"))) = { 1, 2, { 3 } };
int g_count = 7;
int area(struct flags *p) { return p->a * p->c[3] + g_count; }
EOF
for target in bpfel bpfeb; do
    clang -target $target -g -O2 -c btf.c -o btf_$target.o
    llvm-objcopy --dump-section .BTF="$out/btf_$target.bin" btf_$target.o btf_rest_$target.o
done
cd /; rm -rf "$t"
