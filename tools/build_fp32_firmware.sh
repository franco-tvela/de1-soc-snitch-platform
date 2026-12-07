#!/bin/bash
# Build the FP32 resident-worker firmware.
#
# Requires the Snitch LLVM toolchain: stock RISC-V GCC cannot assemble frep.o
# or scfgwi, so without this the SSR and FREP hardware in F1 is unreachable.
#
# bash, not sh, and flags held in an array rather than a string: zsh does not
# word-split unquoted parameter expansions, so a flags-in-a-variable idiom
# silently collapses into one argument and every option is lost. That failure
# looks like a compiler bug -- "couldn't allocate output register", "instruction
# requires Xssr" -- because -mcpu=snitch is among the flags dropped.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
LLVM="${LLVM_BINROOT:-${TOOLCHAINS:-$HOME/builds/toolchains}/riscv32-snitch-llvm-ubuntu2204-15.0.0-snitch-0.5.0/bin}"
OUT="${FP32_FW_OUT:-$ROOT/build/fw}"
WORKERS="${FP32_WORKER_COUNT:-1}"

case "$WORKERS" in
  1|2) ;;
  *) echo "FP32_WORKER_COUNT must be 1 or 2" >&2; exit 2 ;;
esac

CFLAGS=(
  --target=riscv32-unknown-elf
  -mcpu=snitch
  -menable-experimental-extensions
  -mabi=ilp32f            # not upstream's ilp32d: this cluster is rv32imaf,
                          # RVD is 0, so fmadd.d would trap
  -O3
  -ffreestanding
  -fno-builtin
  -fno-common
  -Wall
  "-DFP32_WORKER_COUNT=$WORKERS"
  # Staging batch size, see stage_words() in fp32_worker.c. Boot RAM is only
  # 4 KiB and the loops are unrolled by this factor, so it costs image space:
  # 2/4/8/16 link at 3436/3476/3556/3844 bytes with FP32_WORKER_COUNT=2. The
  # gain saturates at 8 (388 ns/word; 16 measures no better), which is why 8
  # is the default rather than the largest that fits.
  "-DSTAGE_UNROLL=${STAGE_UNROLL:-8}"
  "-I$ROOT/include"
  "-I$ROOT/firmware"
)

LDFLAGS=(
  -nostdlib
  -nostartfiles
  -fuse-ld=lld
  "-T$ROOT/firmware/fp32_link.ld"
)

mkdir -p "$OUT"
rm -f "$OUT"/*.o "$OUT"/*.elf "$OUT"/*.bin

for src in fp32_start.S fp32_worker.c fp32_gemm.c; do
  obj="$OUT/${src%.*}.o"
  "$LLVM/clang" "${CFLAGS[@]}" -c "$ROOT/firmware/$src" -o "$obj"
  echo "  compiled $src"
done

"$LLVM/clang" "${CFLAGS[@]}" "${LDFLAGS[@]}" \
  "$OUT"/fp32_start.o "$OUT"/fp32_worker.o "$OUT"/fp32_gemm.o \
  -o "$OUT/fp32_resident.elf"

"$LLVM/llvm-objcopy" -O binary "$OUT/fp32_resident.elf" "$OUT/fp32_resident.bin"

# The boot RAM is 4 KiB and the driver uploads a fixed-size image.
truncate -s 4096 "$OUT/fp32_resident.bin"

size=$("$LLVM/llvm-size" "$OUT/fp32_resident.elf" | awk 'NR==2 {print $1+$2+$3}')
echo "  image bytes: $size / 4096"
echo "  workers: $WORKERS"
echo "  entry: $("$LLVM/llvm-nm" "$OUT/fp32_resident.elf" | grep ' T _start' | cut -d' ' -f1)"
echo "FP32_FIRMWARE_BUILD_PASS $OUT/fp32_resident.bin"

# ---------------------------------------------------------------------------
# Host client. Built for hardware VFP: the Cortex-A9 has one, and float
# arithmetic must not call into libgcc, which -nostdlib does not link.
ARM="${ARM_PREFIX:-${TOOLCHAINS:-$HOME/builds/toolchains}/gcc-linaro-4.9.4-2017.01-x86_64_arm-linux-gnueabihf/bin/arm-linux-gnueabihf-}"
"${ARM}gcc" -std=gnu11 -march=armv7-a -mfpu=vfpv3-d16 -mfloat-abi=softfp \
  -Os -ffreestanding -fno-builtin -nostdlib -static \
  -Wl,-e,_start -Wl,--build-id=none \
  -I"$ROOT/linux/include" -I"$ROOT/include" \
  "$ROOT/linux/client/fp32_gemm_bench_nolibc.c" -o "$ROOT/build/fp32-gemm-bench"
"${ARM}strip" "$ROOT/build/fp32-gemm-bench"
echo "  client: $(stat -c %s "$ROOT/build/fp32-gemm-bench") bytes"
echo "FP32_CLIENT_BUILD_PASS $ROOT/build/fp32-gemm-bench"

# ---------------------------------------------------------------------------
# MLP inference client. Two translation units, because mlp_common.c is the
# portable forward pass and must stay free of anything Snitch-specific -- it is
# the same object that will later be linked against a CV32E40P backend, and
# keeping it separate is what makes that a comparison of one workload rather
# than of two programs.
#
# VFP is required here for the same reason as the GEMM bench, and doubly so:
# the reference arm runs a float triple loop on the Cortex-A9 in this very
# binary, and a soft-float build would compare the device against libgcc.
"${ARM}gcc" -std=gnu11 -march=armv7-a -mfpu=vfpv3-d16 -mfloat-abi=softfp \
  -O2 -ffreestanding -fno-builtin -nostdlib -static \
  -Wl,-e,_start -Wl,--build-id=none \
  -I"$ROOT/linux/include" -I"$ROOT/include" \
  "$ROOT/linux/client/mlp_snitch_client_nolibc.c" \
  "$ROOT/linux/client/mlp_common.c" \
  -o "$ROOT/build/fp32-mlp"
"${ARM}strip" "$ROOT/build/fp32-mlp"
echo "  mlp client: $(stat -c %s "$ROOT/build/fp32-mlp") bytes"
echo "FP32_MLP_CLIENT_BUILD_PASS $ROOT/build/fp32-mlp"

# ---------------------------------------------------------------------------
# Backend of the interactive digit demo (tools/demo/digit_demo.py): the same
# forward pass, resident, one drawn digit per request on stdin.
"${ARM}gcc" -std=gnu11 -march=armv7-a -mfpu=vfpv3-d16 -mfloat-abi=softfp \
  -O2 -ffreestanding -fno-builtin -nostdlib -static \
  -Wl,-e,_start -Wl,--build-id=none \
  -I"$ROOT/linux/include" -I"$ROOT/include" \
  "$ROOT/linux/client/mlp_digit_nolibc.c" \
  "$ROOT/linux/client/mlp_common.c" \
  -o "$ROOT/build/mlp-digit"
"${ARM}strip" "$ROOT/build/mlp-digit"
echo "  digit demo backend: $(stat -c %s "$ROOT/build/mlp-digit") bytes"
echo "FP32_DIGIT_BUILD_PASS $ROOT/build/mlp-digit"
