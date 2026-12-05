#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Does a transfer actually use the peer path?

`nvidia-smi topo -p2p=rw` answering OK is a capability query, which is why OK plus
the module's p2p=1 readback was still not an answer (docs/FEATURES.md §2 lists the
bidirectional path as unverified). This is the measurement that closes that gap,
and it needs nothing installed: the driver already ships libcuda, and the driver
API is enough to allocate on two cards, enable peer access between them, and time
a copy.

Per pair it checks that the bytes really arrived (not just that the call returned
0), times a 512 MiB device-to-device copy, and repeats it with peer access switched
off. That control is the point: each buffer is allocated inside its own card's
context, so a copy that was never peer-to-peer would run at the same speed with
peer access off, and the table would say so.

Usage: python3 scripts/p2p-copy-test.py        (any user; needs no root)
Exit 0 only if every pair copied and the control agreed.

What it does not prove: that a framework (NCCL, torch) chooses P2P, and anything
about bandwidth targets. It measures one cudaMemcpy-style DtoD copy per pair.

Symbols are resolved as name_v3, then name_v2, then name. The bare names are the
pre-3.2 ABI: cuMemAlloc answers 201 invalid device context while cuMemAlloc_v2 on
the same context works, and a test that trusted the short name would report that
the cards cannot do P2P at all.
"""
import ctypes
import sys

SIZE = 512 << 20
PATTERN = 0xA5A51234
SUCCESS = 0
PEER_ALREADY = 704
PEER_NOT_ENABLED = 705

cu = ctypes.CDLL("libcuda.so.1")

CUdevice = ctypes.c_int
CUcontext = ctypes.c_void_p
CUdeviceptr = ctypes.c_ulonglong


def bind(name, argtypes):
    for cand in (name + "_v3", name + "_v2", name):
        f = getattr(cu, cand, None)
        if f is not None:
            f.argtypes = argtypes
            return f
    print("  ABORT libcuda has no %s at all" % name)
    sys.exit(1)


def err_string(res):
    cu.cuGetErrorString(res, ctypes.byref(s := ctypes.c_char_p()))
    return "%s (%d)" % ((s.value or b"?").decode(), res)


def ck(res, what):
    if res != SUCCESS:
        print("  ABORT %s -> %s" % (what, err_string(res)))
        sys.exit(1)


cuInit = bind("cuInit", [ctypes.c_uint])
cuDeviceGetCount = bind("cuDeviceGetCount", [ctypes.POINTER(ctypes.c_int)])
cuDeviceGet = bind("cuDeviceGet", [ctypes.POINTER(CUdevice), ctypes.c_int])
cuDeviceGetPCIBusId = bind("cuDeviceGetPCIBusId", [ctypes.c_char_p, ctypes.c_int, CUdevice])
cuDeviceGetName = bind("cuDeviceGetName", [ctypes.c_char_p, ctypes.c_int, CUdevice])
cuDevicePrimaryCtxRetain = bind("cuDevicePrimaryCtxRetain", [ctypes.POINTER(CUcontext), CUdevice])
cuDevicePrimaryCtxRelease = bind("cuDevicePrimaryCtxRelease", [CUdevice])
cuCtxSetCurrent = bind("cuCtxSetCurrent", [CUcontext])
cuCtxEnablePeerAccess = bind("cuCtxEnablePeerAccess", [CUcontext, ctypes.c_uint])
cuCtxDisablePeerAccess = bind("cuCtxDisablePeerAccess", [CUcontext])
cuMemAlloc = bind("cuMemAlloc", [ctypes.POINTER(CUdeviceptr), ctypes.c_size_t])
cuMemFree = bind("cuMemFree", [CUdeviceptr])
cuMemsetD32Async = bind("cuMemsetD32Async",
                       [CUdeviceptr, ctypes.c_uint, ctypes.c_size_t, ctypes.c_void_p])
cuMemcpyDtoDAsync = bind("cuMemcpyDtoDAsync",
                         [CUdeviceptr, CUdeviceptr, ctypes.c_size_t, ctypes.c_void_p])
cuMemcpyDtoH = bind("cuMemcpyDtoH", [ctypes.c_void_p, CUdeviceptr, ctypes.c_size_t])
cuStreamCreate = bind("cuStreamCreate", [ctypes.POINTER(ctypes.c_void_p), ctypes.c_uint])
cuStreamSynchronize = bind("cuStreamSynchronize", [ctypes.c_void_p])
cuEventCreate = bind("cuEventCreate", [ctypes.POINTER(ctypes.c_void_p), ctypes.c_uint])
cuEventRecord = bind("cuEventRecord", [ctypes.c_void_p, ctypes.c_void_p])
cuEventSynchronize = bind("cuEventSynchronize", [ctypes.c_void_p])
cuEventElapsedTime = bind("cuEventElapsedTime",
                          [ctypes.POINTER(ctypes.c_float), ctypes.c_void_p, ctypes.c_void_p])

ck(cuInit(0), "cuInit")
count = ctypes.c_int()
ck(cuDeviceGetCount(ctypes.byref(count)), "cuDeviceGetCount")

cards = {}
for i in range(count.value):
    dev = CUdevice()
    ck(cuDeviceGet(ctypes.byref(dev), i), "cuDeviceGet")
    bus = ctypes.create_string_buffer(64)
    ck(cuDeviceGetPCIBusId(bus, 64, dev), "cuDeviceGetPCIBusId")
    name = ctypes.create_string_buffer(128)
    ck(cuDeviceGetName(name, 128, dev), "cuDeviceGetName")
    cards[bus.value.decode().upper()] = (dev, name.value.decode().split("\x00")[0])

print("devices the driver sees:")
for bdf, (_dev, name) in sorted(cards.items()):
    print("  %-14s %s" % (bdf, name))
if len(cards) < 2:
    print("  fewer than two cards, nothing to measure")
    sys.exit(2)

ctx = {}
for bdf, (dev, _n) in cards.items():
    c = CUcontext()
    ck(cuDevicePrimaryCtxRetain(ctypes.byref(c), dev), "primaryCtxRetain " + bdf)
    ctx[bdf] = c


def one_copy(src_bdf, dst_bdf, with_peer):
    """One timed src->dst copy. Returns (bytes_arrived, GiB/s, note)."""
    same = src_bdf == dst_bdf
    if same and not with_peer:
        return (True, 0.0, "same card has no peer toggle")

    ck(cuCtxSetCurrent(ctx[src_bdf]), "setCurrent src")
    stream = ctypes.c_void_p()
    ck(cuStreamCreate(ctypes.byref(stream), 1), "cuStreamCreate")

    if not same:
        if with_peer:
            r = cuCtxEnablePeerAccess(ctx[dst_bdf], 0)
            if r not in (SUCCESS, PEER_ALREADY):
                return (False, 0.0, "cuCtxEnablePeerAccess: " + err_string(r))
        else:
            r = cuCtxDisablePeerAccess(ctx[dst_bdf])
            if r not in (SUCCESS, PEER_NOT_ENABLED):
                return (False, 0.0, "cuCtxDisablePeerAccess: " + err_string(r))
    peer_note = "same card" if same else ("peer on" if with_peer else "peer off")

    src = CUdeviceptr()
    dst = CUdeviceptr()
    n = SIZE // 4
    ck(cuMemAlloc(ctypes.byref(src), SIZE), "cuMemAlloc src")
    if not same:
        ck(cuCtxSetCurrent(ctx[dst_bdf]), "setCurrent dst")
    ck(cuMemAlloc(ctypes.byref(dst), SIZE), "cuMemAlloc dst")
    ck(cuCtxSetCurrent(ctx[src_bdf]), "setCurrent back")

    r = cuMemsetD32Async(src, PATTERN, n, stream)
    if r != SUCCESS:
        return (False, 0.0, "%s: memset src: %s" % (peer_note, err_string(r)))
    r = cuMemsetD32Async(dst, 0, n, stream)
    if r != SUCCESS:
        return (False, 0.0, "%s: clearing the far buffer refused: %s"
                % (peer_note, err_string(r)))
    ck(cuStreamSynchronize(stream), "sync warmup")

    start = ctypes.c_void_p()
    stop = ctypes.c_void_p()
    ck(cuEventCreate(ctypes.byref(start), 0), "cuEventCreate")
    ck(cuEventCreate(ctypes.byref(stop), 0), "cuEventCreate")
    ck(cuEventRecord(start, stream), "record start")
    r = cuMemcpyDtoDAsync(dst, src, SIZE, stream)
    if r != SUCCESS:
        return (False, 0.0, "%s: copy refused: %s" % (peer_note, err_string(r)))
    ck(cuEventRecord(stop, stream), "record stop")
    ck(cuEventSynchronize(stop), "event sync")
    ms = ctypes.c_float()
    ck(cuEventElapsedTime(ctypes.byref(ms), start, stop), "elapsed")

    words = (0, n // 2, n - 1)
    host = (ctypes.c_uint32 * len(words))()
    base = ctypes.addressof(host)
    dst_addr = dst.value
    for i, w in enumerate(words):
        r = cuMemcpyDtoH(ctypes.c_void_p(base + 4 * i), dst_addr + 4 * w, 4)
        if r != SUCCESS:
            return (False, 0.0, "%s: read-back refused: %s" % (peer_note, err_string(r)))
    bad = [i for i in range(len(words)) if host[i] != PATTERN]

    gibs = (SIZE / (1 << 30)) / (ms.value / 1000.0) if ms.value > 0 else 0.0
    cuMemFree(src)
    ck(cuCtxSetCurrent(ctx[dst_bdf]), "setCurrent dst for free")
    cuMemFree(dst)
    ck(cuCtxSetCurrent(ctx[src_bdf]), "setCurrent src after free")

    if bad:
        return (False, gibs, "%s: %d of %d sample words did not match: %s" %
                (peer_note, len(bad), len(words),
                 ", ".join("0x%08x" % host[i] for i in bad)))
    return (True, gibs, peer_note)


order = sorted(cards)
print("\n%d MiB per copy, best of 3, destination contents checked afterwards" % (SIZE >> 20))
print("  %-15s %-15s %8s %9s  %s" % ("from", "to", "GiB/s", "peer off", "verdict"))
rc = 0
for src_bdf in order:
    for dst_bdf in order:
        if src_bdf >= dst_bdf:
            continue
        best = (False, 0.0, "")
        for _ in range(3):
            ok, gibs, detail = one_copy(src_bdf, dst_bdf, True)
            if gibs > best[1]:
                best = (ok, gibs, detail)
            if not ok:
                break
        off_ok, off_gibs, off_detail = one_copy(src_bdf, dst_bdf, False)

        if not best[0]:
            print("  %-15s %-15s %8s %9s  FAILED: %s" %
                  (src_bdf, dst_bdf, "-", "-", best[2]))
            rc = 1
            continue
        if not off_ok:
            tail = "with that off the far buffer is unreachable (%s) -> the fast copy " \
                   "could only have been the peer path" % off_detail
        elif off_gibs > best[1] * 0.8:
            tail = ("peer off is %.2f GiB/s, the same speed: the fast copy was NOT "
                    "the peer path" % off_gibs)
            rc = 1
        elif off_gibs > 0:
            tail = ("peer off drops to %.2f GiB/s, %.1fx slower: the copy used the peer "
                    "path" % (off_gibs, best[1] / off_gibs))
        else:
            tail = "peer off measured 0"
        print("  %-15s %-15s %8.2f %9s  %s" %
              (src_bdf, dst_bdf, best[1], ("%.2f" % off_gibs) if off_ok else "refused", tail))

b0 = order[0]
ok0, gibs0, _d0 = one_copy(b0, b0, True)
print("\n  same-card baseline on %s: %s GiB/s" %
      (b0, ("%.2f" % gibs0) if ok0 else "failed"))

for bdf, c in ctx.items():
    cuCtxSetCurrent(c)
    cuDevicePrimaryCtxRelease(cards[bdf][0])
sys.exit(rc)
