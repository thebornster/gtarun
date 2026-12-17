# Procedural, seamlessly tiling ground textures (RGB PIL images).
import numpy as np
from PIL import Image

N = 512


def noise(seed, lo, hi, n=N):
    """Periodic band-limited noise in [0, 1] with features between n/hi and n/lo pixels."""
    rng = np.random.default_rng(seed)
    f = np.hypot(*np.meshgrid(np.fft.fftfreq(n) * n, np.fft.fftfreq(n) * n))
    spec = (rng.normal(size=(n, n)) + 1j * rng.normal(size=(n, n))) * ((f >= lo) & (f <= hi)) / np.maximum(f, 1)
    v = np.real(np.fft.ifft2(spec))
    return (v - v.min()) / (v.max() - v.min())


def img(a):
    return Image.fromarray(np.clip(a, 0, 255).astype(np.uint8))


def tint(base, *layers):
    a = np.ones((N, N, 3)) * np.array(base, float)
    for amp, layer in layers:
        a += (layer[..., None] - 0.5) * amp
    return a


def asphalt():
    a = tint((74, 74, 76), (26, noise(1, 40, 200)), (14, noise(2, 4, 16)))
    speck = noise(3, 150, 256) > 0.72
    a[speck] += 28
    return img(a)


def slabs(cell, base, var, grout, seed):
    rng = np.random.default_rng(seed)
    a = tint(base, (18, noise(seed, 60, 256)), (10, noise(seed + 1, 3, 10)))
    k = N // cell
    for j in range(k):
        for i in range(k):
            a[j * cell:(j + 1) * cell, i * cell:(i + 1) * cell] += rng.normal(0, var)
        a[j * cell:j * cell + 2, :] = grout
        a[:, j * cell:j * cell + 2] = grout
    return a


def stone():
    # Pale cream travertine, 0.5 m slabs on a 4 m tile.
    return img(slabs(64, (222, 214, 196), 6, (176, 168, 152), 10))


def pavers():
    # Grey concrete sidewalk pavers, 0.25 m on a 2 m tile.
    return img(slabs(64, (158, 156, 150), 9, (110, 108, 104), 11))


def brick():
    # 0.2 x 0.1 m pavers in running bond on a 3.2 m tile.
    rng = np.random.default_rng(20)
    a = tint((160, 80, 60), (16, noise(21, 60, 256)), (10, noise(22, 3, 10)))
    for row in range(N // 16):
        ys = slice(row * 16, row * 16 + 16)
        off = 16 if row % 2 else 0
        for i in range(N // 32 + 1):
            x0 = i * 32 - off
            a[ys, max(0, x0):min(N, x0 + 32)] += rng.normal(0, 12, 3) * 0.3 + rng.normal(0, 12)
            if 0 <= x0 < N:
                a[ys, x0:x0 + 2] = (176, 166, 150)
        a[row * 16:row * 16 + 2] = (176, 166, 150)
    return img(a)


def grass():
    a = tint((72, 112, 46), (40, noise(30, 2, 12)), (34, noise(31, 60, 256)), (20, noise(32, 150, 256)))
    return img(a)


def bed():
    soil = tint((86, 66, 46), (24, noise(40, 30, 200)))
    leaves = tint((44, 86, 34), (40, noise(41, 40, 160)), (20, noise(42, 4, 20)))
    m = (noise(43, 8, 40) > 0.52)[..., None]
    return img(np.where(m, leaves, soil))


def curb():
    return img(tint((196, 193, 186), (16, noise(50, 20, 200)), (8, noise(51, 2, 8))))


def sand():
    return img(tint((196, 176, 136), (22, noise(60, 20, 120)), (26, noise(61, 150, 256))))


def wallstone():
    # Rough reddish-brown stone blocks in uneven courses, 2 m tile.
    rng = np.random.default_rng(70)
    a = tint((150, 92, 72), (26, noise(71, 20, 160)), (18, noise(72, 120, 256)))
    y = 0
    while y < N:
        h = int(rng.integers(40, 72)) if y + 72 < N else N - y
        x = int(rng.integers(0, 60))
        while x < N + 60:
            w = int(rng.integers(70, 140))
            a[y:y + h, max(0, x):min(N, x + w)] += rng.normal(0, 14)
            a[y:y + h, x % N:x % N + 3] = (96, 74, 64)
            x += w
        a[y:y + 3] = (96, 74, 64)
        y += h
    return img(a)


def hedge():
    leaves = tint((46, 84, 36), (60, noise(80, 60, 256)), (30, noise(81, 8, 40)))
    return img(leaves)
