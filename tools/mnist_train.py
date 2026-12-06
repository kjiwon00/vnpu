#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""
MNIST MLP(784-128-10)를 학습하고 vnpu가 실행할 수 있는 INT8 모델로 양자화한다 (호스트에서 실행).

    ~/workspace/venv/bin/python tools/mnist_train.py --mnist ~/workspace/mnist --out data

입력: MNIST 원본 파일 4개(*.gz). 출력(게스트에서 /vnpu/data로 보인다):
    data/mnist_model.bin   INT8 가중치, int32 bias, REQUANT 인자
    data/mnist_test.bin    양자화한 시험 이미지 1만 장과 정답

장치에서 도는 계산 (tests/mnist.c가 job으로 보낸다):
    x  = 픽셀 >> 1                               int8 [m][784]   (0 ~ 127)
    h  = GEMM(x, W1) + b1                        int32 [m][128]
    h8 = RELU(REQUANT(h, mult, shift, zp=0))     int8 [m][128]
    y  = GEMM(h8, W2) + b2                       int32 [m][10]   → argmax가 예측 숫자

양자화는 대칭(zero point 0), 텐서마다 scale 하나다.
    x 실제값 = x_q / 127,  W 실제값 = W_q * s_w,  h8 실제값 = h8_q * s_h
    b1_q = round(b1 / (s_x * s_w1)),  b2_q = round(b2 / (s_h * s_w2))
    REQUANT 배율 M = s_x * s_w1 / s_h ≈ mult / 2^shift
마지막 층은 argmax만 필요해서 REQUANT하지 않는다(배율이 양수라 순위가 같다).

여기서 장치 연산을 정수로 그대로 흉내 내(DESIGN.md 8.2절) 그 정확도를 함께 출력한다.
tests/mnist.c의 NPU 결과가 이 값과 같아야 한다.
"""
import argparse
import gzip
import os
import struct
import sys
import time

import numpy as np

IN, HID, OUT = 784, 128, 10

MODEL_MAGIC = 0x4D504E56    # "VNPM"
TEST_MAGIC = 0x54504E56     # "VNPT"


def load_idx(path, offset):
    with gzip.open(path) as f:
        return np.frombuffer(f.read(), np.uint8, offset=offset)


def load_mnist(d):
    tx = load_idx(os.path.join(d, "train-images-idx3-ubyte.gz"), 16).reshape(-1, IN)
    ty = load_idx(os.path.join(d, "train-labels-idx1-ubyte.gz"), 8)
    vx = load_idx(os.path.join(d, "t10k-images-idx3-ubyte.gz"), 16).reshape(-1, IN)
    vy = load_idx(os.path.join(d, "t10k-labels-idx1-ubyte.gz"), 8)
    return tx, ty, vx, vy


def quant_input(pixels):
    """픽셀(0 ~ 255) → int8 입력(0 ~ 127). 학습도 같은 값(x_q / 127)으로 해서 차이가 없게 한다"""
    return (pixels >> 1).astype(np.int8)


def train(x, y, epochs, seed):
    """float32 MLP, softmax cross entropy, Adam"""
    rng = np.random.default_rng(seed)
    W1 = (rng.standard_normal((IN, HID)) * np.sqrt(2 / IN)).astype(np.float32)
    b1 = np.zeros(HID, np.float32)
    W2 = (rng.standard_normal((HID, OUT)) * np.sqrt(2 / HID)).astype(np.float32)
    b2 = np.zeros(OUT, np.float32)
    params = [W1, b1, W2, b2]
    m = [np.zeros_like(p) for p in params]
    v = [np.zeros_like(p) for p in params]
    lr, beta1, beta2, eps, step = 1e-3, 0.9, 0.999, 1e-8, 0
    onehot = np.eye(OUT, dtype=np.float32)

    for ep in range(epochs):
        order = rng.permutation(len(x))
        t0 = time.time()
        for s in range(0, len(x), 128):
            idx = order[s:s + 128]
            xb, yb = x[idx], onehot[y[idx]]
            h = np.maximum(xb @ W1 + b1, 0)
            z = h @ W2 + b2
            z -= z.max(axis=1, keepdims=True)
            p = np.exp(z)
            p /= p.sum(axis=1, keepdims=True)

            dz = (p - yb) / len(idx)
            dh = (dz @ W2.T) * (h > 0)
            grads = [xb.T @ dh, dh.sum(0), h.T @ dz, dz.sum(0)]

            step += 1
            for i, (prm, g) in enumerate(zip(params, grads)):
                m[i] = beta1 * m[i] + (1 - beta1) * g
                v[i] = beta2 * v[i] + (1 - beta2) * g * g
                mh = m[i] / (1 - beta1 ** step)
                vh = v[i] / (1 - beta2 ** step)
                prm -= lr * mh / (np.sqrt(vh) + eps)
        print(f"  epoch {ep + 1}/{epochs}  {time.time() - t0:.1f}s")
    return W1, b1, W2, b2


def float_predict(x, W1, b1, W2, b2):
    return (np.maximum(x @ W1 + b1, 0) @ W2 + b2).argmax(1)


def quant_sym(w):
    """대칭 int8: w ≈ w_q * scale"""
    scale = float(np.abs(w).max()) / 127
    return np.clip(np.round(w / scale), -127, 127).astype(np.int8), scale


def mult_shift(M):
    """M ≈ mult / 2^shift. mult는 int32 양수, shift는 0 ~ 31 (DESIGN.md 8.2 REQUANT)"""
    shift = 31
    while shift > 0 and round(M * (1 << shift)) >= 1 << 31:
        shift -= 1
    mult = int(round(M * (1 << shift)))
    assert 0 < mult < 1 << 31
    return mult, shift


# ---- 장치 연산의 정수 흉내 (engine.c와 같은 결과) ----

def dev_gemm(a, b, bias):
    acc = a.astype(np.int64) @ b.astype(np.int64) + bias.astype(np.int64)
    return ((acc + (1 << 31)) % (1 << 32) - (1 << 31)).astype(np.int32)   # 32비트 wraparound


def dev_requant(src, mult, shift, zp):
    t = src.astype(np.int64) * mult
    if shift:
        t = (t + (1 << (shift - 1))) >> shift
    return np.clip(t + zp, -128, 127).astype(np.int8)


def dev_predict(xq, model):
    W1q, b1q, W2q, b2q, mult, shift = model
    h8 = np.maximum(dev_requant(dev_gemm(xq, W1q, b1q), mult, shift, 0), 0)
    return dev_gemm(h8, W2q, b2q).argmax(1)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[1])
    ap.add_argument("--mnist", default=os.path.expanduser("~/workspace/mnist"),
                    help="MNIST *.gz 파일이 있는 디렉터리")
    ap.add_argument("--out", default="data", help="출력 디렉터리 (레포의 data/)")
    ap.add_argument("--epochs", type=int, default=8)
    ap.add_argument("--seed", type=int, default=1)
    args = ap.parse_args()

    tx, ty, vx, vy = load_mnist(args.mnist)
    txq, vxq = quant_input(tx), quant_input(vx)
    s_x = 1 / 127
    xtrain = txq.astype(np.float32) * s_x
    xtest = vxq.astype(np.float32) * s_x

    print(f"학습: {len(tx)}장, 784-{HID}-10, {args.epochs} epoch")
    W1, b1, W2, b2 = train(xtrain, ty, args.epochs, args.seed)
    acc_f = (float_predict(xtest, W1, b1, W2, b2) == vy).mean()

    # 양자화
    W1q, s_w1 = quant_sym(W1)
    W2q, s_w2 = quant_sym(W2)
    b1q = np.round(b1 / (s_x * s_w1)).astype(np.int32)
    h_float = np.maximum(xtrain @ W1 + b1, 0)          # 보정: 학습 데이터에서 은닉층 범위
    s_h = float(np.percentile(h_float, 99.99)) / 127
    b2q = np.round(b2 / (s_h * s_w2)).astype(np.int32)
    mult, shift = mult_shift(s_x * s_w1 / s_h)
    model = (W1q, b1q, W2q, b2q, mult, shift)
    acc_q = (dev_predict(vxq, model) == vy).mean()

    print(f"정확도 (시험 {len(vy)}장): float32 {acc_f * 100:.2f}%, "
          f"INT8 장치 흉내 {acc_q * 100:.2f}%")
    print(f"REQUANT mult {mult}, shift {shift} (배율 {mult / (1 << shift):.3e})")

    os.makedirs(args.out, exist_ok=True)
    mpath = os.path.join(args.out, "mnist_model.bin")
    with open(mpath, "wb") as f:
        # 32바이트 헤더: magic, version, in, hidden, out, mult, shift, zp
        f.write(struct.pack("<IIIIIiIi", MODEL_MAGIC, 1, IN, HID, OUT, mult, shift, 0))
        f.write(W1q.tobytes())                       # int8  [784][128]  (GEMM의 B, 행 우선)
        f.write(b1q.astype("<i4").tobytes())         # int32 [128]
        f.write(W2q.tobytes())                       # int8  [128][10]
        f.write(b2q.astype("<i4").tobytes())         # int32 [10]
    tpath = os.path.join(args.out, "mnist_test.bin")
    with open(tpath, "wb") as f:
        # 16바이트 헤더: magic, 장 수, 784, INT8 장치 흉내 정확도(만분율)
        f.write(struct.pack("<IIII", TEST_MAGIC, len(vy), IN, int(round(acc_q * 10000))))
        f.write(vxq.tobytes())                       # int8 [N][784]
        f.write(vy.astype(np.uint8).tobytes())       # uint8 [N]
    print(f"저장: {mpath} ({os.path.getsize(mpath)} B), {tpath} ({os.path.getsize(tpath)} B)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
