import ctypes, os, sys, time

cudart = ctypes.CDLL("libcudart.so")
cudart.cudaMemcpyPeer.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_void_p, ctypes.c_int, ctypes.c_size_t]
cudart.cudaMemcpyPeerAsync.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_void_p, ctypes.c_int, ctypes.c_size_t, ctypes.c_void_p]
cudart.cudaStreamCreate.argtypes = [ctypes.POINTER(ctypes.c_void_p)]
cudart.cudaStreamSynchronize.argtypes = [ctypes.c_void_p]
cudart.cudaStreamDestroy.argtypes = [ctypes.c_void_p]
cudart.cudaEventCreate.argtypes = [ctypes.POINTER(ctypes.c_void_p)]
cudart.cudaEventRecord.argtypes = [ctypes.c_void_p, ctypes.c_void_p]
cudart.cudaEventSynchronize.argtypes = [ctypes.c_void_p]
cudart.cudaEventElapsedTime.argtypes = [ctypes.POINTER(ctypes.c_float), ctypes.c_void_p, ctypes.c_void_p]
cudart.cudaEventDestroy.argtypes = [ctypes.c_void_p]

N = 4
# Enable P2P across all 12 directed pairs
for i in range(N):
    assert cudart.cudaSetDevice(i) == 0
    for j in range(N):
        if i == j: continue
        can = ctypes.c_int(-1)
        assert cudart.cudaDeviceCanAccessPeer(ctypes.byref(can), i, j) == 0 and can.value == 1
        rc = cudart.cudaDeviceEnablePeerAccess(j, 0)
        assert rc == 0, f"EnablePeerAccess({i}->{j}) rc={rc}"

print("=== 1. 12-Pair Alias-Proof Content Integrity Check (4 KiB + 32 MiB, seeded dst) ===")
passed = 0
for s in range(N):
    for d in range(N):
        if s == d: continue
        for sz in (4096, 32 * 1024 * 1024):
            src_h = bytearray(os.urandom(sz))
            seed_h = bytearray((b ^ 0xA5) for b in src_h)
            out_h = bytearray(sz)
            d_src = ctypes.c_void_p()
            d_dst = ctypes.c_void_p()
            assert cudart.cudaSetDevice(s) == 0
            assert cudart.cudaMalloc(ctypes.byref(d_src), ctypes.c_size_t(sz)) == 0
            assert cudart.cudaMemcpy(d_src, (ctypes.c_ubyte * sz).from_buffer(src_h), ctypes.c_size_t(sz), 1) == 0
            assert cudart.cudaSetDevice(d) == 0
            assert cudart.cudaMalloc(ctypes.byref(d_dst), ctypes.c_size_t(sz)) == 0
            assert cudart.cudaMemcpy(d_dst, (ctypes.c_ubyte * sz).from_buffer(seed_h), ctypes.c_size_t(sz), 1) == 0
            assert cudart.cudaDeviceSynchronize() == 0

            assert cudart.cudaMemcpyPeer(d_dst, d, d_src, s, ctypes.c_size_t(sz)) == 0
            assert cudart.cudaDeviceSynchronize() == 0
            assert cudart.cudaMemcpy((ctypes.c_ubyte * sz).from_buffer(out_h), d_dst, ctypes.c_size_t(sz), 2) == 0
            assert cudart.cudaDeviceSynchronize() == 0

            assert out_h == src_h, f"CONTENT MISMATCH on {s}->{d} sz={sz}"
            cudart.cudaSetDevice(s); cudart.cudaFree(d_src)
            cudart.cudaSetDevice(d); cudart.cudaFree(d_dst)
        passed += 1
        print(f"  {s} -> {d}: PASS (4 KiB + 32 MiB bit-exact)")
print(f"INTEGRITY: {passed}/12 directed pairs PASS")

print("\n=== 2. 12-Pair Unidirectional Bandwidth (256 MiB x 8) & Small-Copy Latency (4B x 2000) ===")
sz = 256 * 1024 * 1024
bufs = []
streams = []
for i in range(N):
    assert cudart.cudaSetDevice(i) == 0
    p = ctypes.c_void_p()
    assert cudart.cudaMalloc(ctypes.byref(p), ctypes.c_size_t(sz)) == 0
    assert cudart.cudaMemset(p, i + 1, ctypes.c_size_t(sz)) == 0
    st = ctypes.c_void_p()
    assert cudart.cudaStreamCreate(ctypes.byref(st)) == 0
    bufs.append(p)
    streams.append(st)

uni_mat = [[0.0]*N for _ in range(N)]
lat_mat = [[0.0]*N for _ in range(N)]
for s in range(N):
    for d in range(N):
        if s == d: continue
        assert cudart.cudaSetDevice(s) == 0
        # warmup
        assert cudart.cudaMemcpyPeerAsync(bufs[d], d, bufs[s], s, ctypes.c_size_t(sz), streams[s]) == 0
        assert cudart.cudaStreamSynchronize(streams[s]) == 0
        # bw
        e0, e1 = ctypes.c_void_p(), ctypes.c_void_p()
        cudart.cudaEventCreate(ctypes.byref(e0)); cudart.cudaEventCreate(ctypes.byref(e1))
        cudart.cudaEventRecord(e0, streams[s])
        for _ in range(8):
            assert cudart.cudaMemcpyPeerAsync(bufs[d], d, bufs[s], s, ctypes.c_size_t(sz), streams[s]) == 0
        cudart.cudaEventRecord(e1, streams[s])
        cudart.cudaEventSynchronize(e1)
        ms = ctypes.c_float()
        cudart.cudaEventElapsedTime(ctypes.byref(ms), e0, e1)
        uni_mat[s][d] = (sz * 8 / 1e9) / (ms.value / 1000.0)
        # latency (4 bytes x 2000)
        cudart.cudaEventRecord(e0, streams[s])
        for _ in range(2000):
            assert cudart.cudaMemcpyPeerAsync(bufs[d], d, bufs[s], s, ctypes.c_size_t(4), streams[s]) == 0
        cudart.cudaEventRecord(e1, streams[s])
        cudart.cudaEventSynchronize(e1)
        cudart.cudaEventElapsedTime(ctypes.byref(ms), e0, e1)
        lat_mat[s][d] = (ms.value * 1000.0) / 2000.0
        cudart.cudaEventDestroy(e0); cudart.cudaEventDestroy(e1)

print("Unidirectional Bandwidth (GB/s):")
print("      " + " ".join(f"  GPU{j} " for j in range(N)))
for i in range(N):
    row = " ".join(f"{uni_mat[i][j]:6.2f}" if i != j else "     -" for j in range(N))
    print(f"GPU{i}: {row}")

print("P2P Copy Latency (us, 4B cudaMemcpyPeerAsync):")
print("      " + " ".join(f"  GPU{j} " for j in range(N)))
for i in range(N):
    row = " ".join(f"{lat_mat[i][j]:6.2f}" if i != j else "     -" for j in range(N))
    print(f"GPU{i}: {row}")

print("\n=== 3. Bidirectional Bandwidth (6 pairs, 256 MiB x 8 simultaneous) ===")
bufs2 = []
for i in range(N):
    assert cudart.cudaSetDevice(i) == 0
    p = ctypes.c_void_p()
    assert cudart.cudaMalloc(ctypes.byref(p), ctypes.c_size_t(sz)) == 0
    bufs2.append(p)

for i in range(N):
    for j in range(i+1, N):
        # warmup
        cudart.cudaSetDevice(i); cudart.cudaMemcpyPeerAsync(bufs2[j], j, bufs[i], i, ctypes.c_size_t(sz), streams[i])
        cudart.cudaSetDevice(j); cudart.cudaMemcpyPeerAsync(bufs2[i], i, bufs[j], j, ctypes.c_size_t(sz), streams[j])
        cudart.cudaStreamSynchronize(streams[i]); cudart.cudaStreamSynchronize(streams[j])
        t0 = time.perf_counter()
        for _ in range(8):
            cudart.cudaSetDevice(i); cudart.cudaMemcpyPeerAsync(bufs2[j], j, bufs[i], i, ctypes.c_size_t(sz), streams[i])
            cudart.cudaSetDevice(j); cudart.cudaMemcpyPeerAsync(bufs2[i], i, bufs[j], j, ctypes.c_size_t(sz), streams[j])
        cudart.cudaStreamSynchronize(streams[i]); cudart.cudaStreamSynchronize(streams[j])
        dt = time.perf_counter() - t0
        bidir = (2 * sz * 8 / 1e9) / dt
        print(f"  GPU{i} <-> GPU{j}: {bidir:6.2f} GB/s aggregate ({bidir/2:.2f} GB/s/dir)")

print("\n=== 4. 4-GPU Concurrent Ring (0->1->2->3->0, 256 MiB x 8) ===")
t0 = time.perf_counter()
for _ in range(8):
    for i in range(N):
        j = (i + 1) % N
        cudart.cudaSetDevice(i)
        cudart.cudaMemcpyPeerAsync(bufs2[j], j, bufs[i], i, ctypes.c_size_t(sz), streams[i])
for i in range(N):
    cudart.cudaStreamSynchronize(streams[i])
dt = time.perf_counter() - t0
ring_agg = (4 * sz * 8 / 1e9) / dt
print(f"  4-GPU Ring aggregate: {ring_agg:.2f} GB/s ({ring_agg/4:.2f} GB/s per link)")

for i in range(N):
    cudart.cudaSetDevice(i)
    cudart.cudaStreamDestroy(streams[i])
    cudart.cudaFree(bufs[i])
    cudart.cudaFree(bufs2[i])
