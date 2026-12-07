#!/usr/bin/env python3
"""
Train the MNIST MLP that the Snitch offload workload runs, and export it as a
C header the board can carry without a filesystem or a network.

The network shape is chosen by the job ABI, not by accuracy. See mlp.h for the
tiling arithmetic; the short version is that every layer must decompose into
GEMM tiles satisfying

    M*K <= 256      A region, 4 KiB window
    K*N <= 256      B region
    M*N <= 448      C region
    N % 8 == 0      or fp32_gemm_ssr_frep falls back to the serial kernel
    M % 2 == 0, K >= 16     or the dual-A kernel is gated out

784 -> 64 -> 10 with a batch of 16 satisfies all of them at tile (16, 16, 16),
and 784 = 49*16 and 64 = 4*16 divide exactly, so there are no partial tiles to
special-case.

Batching is not a performance flourish, it is a correctness requirement for the
comparison being made. Single-sample inference is a matrix-vector product, N=1,
which fails N % 8 == 0 and runs entirely on the serial kernel -- it would
measure none of SSR, FREP or dual-A. Batch 16 makes N the batch dimension and
puts every job on the streaming path.

Usage:
    python3 tools/train_mlp.py                  # train, export, report
    python3 tools/train_mlp.py --epochs 30      # longer run
"""

import argparse
import gzip
import hashlib
import os
import struct
import sys
import urllib.request

import numpy as np

MIRROR = "https://ossci-datasets.s3.amazonaws.com/mnist/"
FILES = {
    "train_x": "train-images-idx3-ubyte.gz",
    "train_y": "train-labels-idx1-ubyte.gz",
    "test_x": "t10k-images-idx3-ubyte.gz",
    "test_y": "t10k-labels-idx1-ubyte.gz",
}

IN_DIM = 784
HIDDEN = 64
OUT_DIM = 10
BATCH = 16


def fetch(cache_dir):
    os.makedirs(cache_dir, exist_ok=True)
    out = {}
    for key, name in FILES.items():
        path = os.path.join(cache_dir, name)
        if not os.path.exists(path):
            sys.stderr.write(f"fetching {name}\n")
            urllib.request.urlretrieve(MIRROR + name, path)
        out[key] = path
    return out


def read_idx(path):
    with gzip.open(path, "rb") as f:
        magic, count = struct.unpack(">II", f.read(8))
        if magic == 0x803:
            rows, cols = struct.unpack(">II", f.read(8))
            data = np.frombuffer(f.read(), dtype=np.uint8)
            return data.reshape(count, rows * cols)
        if magic == 0x801:
            return np.frombuffer(f.read(), dtype=np.uint8)
        raise ValueError(f"unexpected magic {magic:#x} in {path}")


def train(xtr, ytr, xte, yte, epochs, seed):
    rng = np.random.default_rng(seed)

    # He initialisation for the ReLU layer, Xavier for the linear output.
    w1 = (rng.standard_normal((HIDDEN, IN_DIM)) * np.sqrt(2.0 / IN_DIM)).astype(np.float32)
    b1 = np.zeros(HIDDEN, dtype=np.float32)
    w2 = (rng.standard_normal((OUT_DIM, HIDDEN)) * np.sqrt(1.0 / HIDDEN)).astype(np.float32)
    b2 = np.zeros(OUT_DIM, dtype=np.float32)

    onehot = np.eye(OUT_DIM, dtype=np.float32)[ytr]
    lr, n = 0.1, xtr.shape[0]

    for epoch in range(epochs):
        order = rng.permutation(n)
        for start in range(0, n - BATCH + 1, BATCH):
            idx = order[start:start + BATCH]
            x, t = xtr[idx], onehot[idx]

            h_pre = x @ w1.T + b1
            h = np.maximum(h_pre, 0.0)
            logits = h @ w2.T + b2

            # softmax + cross-entropy gradient
            z = logits - logits.max(axis=1, keepdims=True)
            p = np.exp(z)
            p /= p.sum(axis=1, keepdims=True)
            dlogits = (p - t) / BATCH

            gw2 = dlogits.T @ h
            gb2 = dlogits.sum(axis=0)
            dh = (dlogits @ w2) * (h_pre > 0)
            gw1 = dh.T @ x
            gb1 = dh.sum(axis=0)

            w2 -= lr * gw2; b2 -= lr * gb2
            w1 -= lr * gw1; b1 -= lr * gb1

        acc = accuracy(xte, yte, w1, b1, w2, b2)
        sys.stderr.write(f"epoch {epoch + 1:3d}  test accuracy {acc * 100:.2f}%\n")

    return w1.astype(np.float32), b1, w2.astype(np.float32), b2


def forward(x, w1, b1, w2, b2):
    h = np.maximum(x @ w1.T + b1, 0.0)
    return h @ w2.T + b2


def accuracy(x, y, w1, b1, w2, b2):
    return float((forward(x, w1, b1, w2, b2).argmax(axis=1) == y).mean())


def emit_array(fh, name, arr):
    flat = arr.reshape(-1).astype(np.float32)
    fh.write(f"static const float {name}[{flat.size}] = {{\n")
    for i in range(0, flat.size, 6):
        chunk = ", ".join(f"{v:.9e}f" for v in flat[i:i + 6])
        fh.write(f"    {chunk},\n")
    fh.write("};\n\n")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--epochs", type=int, default=12)
    ap.add_argument("--seed", type=int, default=20260806)
    ap.add_argument("--samples", type=int, default=256,
                    help="test images embedded in the header, multiple of 16")
    ap.add_argument("--cache", default=os.path.expanduser("~/.cache/mnist"))
    ap.add_argument("--out", default="include/mlp_weights.h")
    args = ap.parse_args()

    if args.samples % BATCH:
        ap.error(f"--samples must be a multiple of {BATCH}")

    paths = fetch(args.cache)
    xtr = read_idx(paths["train_x"]).astype(np.float32) / 255.0
    ytr = read_idx(paths["train_y"]).astype(np.int64)
    xte = read_idx(paths["test_x"]).astype(np.float32) / 255.0
    yte = read_idx(paths["test_y"]).astype(np.int64)

    w1, b1, w2, b2 = train(xtr, ytr, xte, yte, args.epochs, args.seed)
    acc = accuracy(xte, yte, w1, b1, w2, b2)

    # The embedded sample set is the head of the test split, so it is
    # reproducible and never touched by training.
    sx, sy = xte[:args.samples], yte[:args.samples]
    sample_acc = accuracy(sx, sy, w1, b1, w2, b2)

    with open(args.out, "w") as fh:
        fh.write(f"""/*
 * MNIST MLP weights -- GENERATED by tools/train_mlp.py, do not edit.
 *
 *   shape      {IN_DIM} -> {HIDDEN} -> {OUT_DIM}, ReLU hidden, linear output
 *   test accuracy   {acc * 100:.2f}%  (full 10k test split)
 *   embedded set    {args.samples} images, head of the test split, {sample_acc * 100:.2f}%
 *   seed            {args.seed}
 *
 * Inputs are pixel/255.0 in [0,1]. Row-major throughout: W1 is [{HIDDEN}][{IN_DIM}],
 * W2 is [{OUT_DIM}][{HIDDEN}]. The forward pass the device computes is
 *
 *     h = relu(W1 . x + b1)
 *     y =      W2 . h + b2
 *
 * with x held as [{IN_DIM}][batch] so that the batch is the GEMM N dimension.
 * See mlp.h for why the batch has to be the N dimension.
 */
#ifndef MLP_WEIGHTS_H
#define MLP_WEIGHTS_H

#define MLP_IN_DIM      {IN_DIM}
#define MLP_HIDDEN      {HIDDEN}
#define MLP_OUT_DIM     {OUT_DIM}
#define MLP_BATCH       {BATCH}
#define MLP_SAMPLES     {args.samples}

""")
        emit_array(fh, "mlp_w1", w1)
        emit_array(fh, "mlp_b1", b1)
        emit_array(fh, "mlp_w2", w2)
        emit_array(fh, "mlp_b2", b2)
        emit_array(fh, "mlp_samples", sx)

        fh.write(f"static const unsigned char mlp_labels[{args.samples}] = {{\n")
        for i in range(0, args.samples, 20):
            fh.write("    " + ", ".join(str(int(v)) for v in sy[i:i + 20]) + ",\n")
        fh.write("};\n\n#endif /* MLP_WEIGHTS_H */\n")

    with open(args.out, "rb") as fh:
        digest = hashlib.sha256(fh.read()).hexdigest()

    sys.stderr.write(
        f"\nwrote {args.out}\n"
        f"  sha256          {digest}\n"
        f"  test accuracy   {acc * 100:.2f}%\n"
        f"  embedded set    {sample_acc * 100:.2f}% over {args.samples} images\n"
    )


if __name__ == "__main__":
    main()
