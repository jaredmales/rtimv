# Code Review and Remediation Plan

The review covers the local viewer, image sources, and gRPC client and server at baseline `9074492`. It focuses on correctness, memory safety, concurrency, and frame-processing costs. The client and server continue to use SSH tunnels. Login security is outside scope.

## High-priority fixes

Each item lists the commit that fixes it.

1. **Control-panel numeric formatting** (`3654046`). Fixed-width `sprintf` calls can overrun stack buffers with large pixel or scale values. Use dynamic Qt strings and ensure normalized slider positions are finite and bounded before converting them to integers. [Control panel](../../src/gui/rtimvControlPanel.cpp)
2. **milkzmq frame validation** (`d7db79c`). The decoder trusts its payload length and frame dimensions, reads potentially unaligned fields, and ignores XRIF errors. Validate the format and byte counts, check decoder results, and publish only successfully decoded frames. [milkzmq reader](../../src/common/images/mzmqImage.cpp)
3. **milkzmq receiver lifetime** (`812abb7`). The destructor races the receiver, destroys its ZeroMQ context before the worker exits, and leaves a joinable thread. The frame buffer also has mismatched array allocation and deletion. Stop and unblock the worker, join it before destroying resources, and give the buffer RAII ownership. [milkzmq reader](../../src/common/images/mzmqImage.cpp)
4. **Server idle retirement** (`bf59891`). A handler can acquire a raw session pointer after the reaper's activity check and before erasure. Recheck the session and activity under the exclusive registry lock, and protect active handlers and reactors from retirement. [Server](../../src/server/rtimvServer.cpp)
5. **Server frame and region concurrency** (`aff9ade`). Pixel lookup can race an image resize. Stats calculations modify a shared vector under shared locks, and related RPC handlers mutate processing state from gRPC threads. Serialize image-dependent operations on the image owner thread so reads and region results use a consistent frame. [Base image pipeline](../../src/common/rtimvBase.cpp) · [Server handlers](../../src/server/rtimvServer.cpp)
6. **FITS dimensions and allocation sizes** (`513964a`). The readers assume a second axis and supply three-element coordinate arrays to CFITSIO regardless of the actual axis count. Validate supported dimensions and check products before allocating buffers or forming pixel offsets. [FITS file reader](../../src/common/images/fitsImage.cpp) · [FITS directory reader](../../src/common/images/fitsDirectory.cpp)

## Correctness fixes

- **FITS loading, recovery, and cube stepping** (`f5bb2be`). A one-file FITS directory now displays its first frame. The file reader accepts case-insensitive `.fit` and `.fits` suffixes, retries when a live path disappears, and wraps signed cube steps using the last requested frame. [FITS file reader](../../src/common/images/fitsImage.cpp) · [FITS directory reader](../../src/common/images/fitsDirectory.cpp)
- **Calibration fallback** (`eb4ca90`). Dark subtraction and ordinary masking now use whichever sources are available and match the science dimensions. Losing or regaining a correction also refreshes a stationary science frame. [Calibration](../../src/common/rtimvBase.cpp)
- **Remote metadata and scale writes** (`6396899`). The client now applies timeout metadata by server state revision, independently of JPEG frame serials. Scale writes acknowledge a server revision and the newest queued limit is sent after the in-flight write completes. The displayed limits come from accepted image metadata. With older servers, the client still orders metadata by valid-frame serial. [Server replies](../../src/server/rtimvServerThread.cpp) · [Client state](../../src/server/rtimvClientBase.cpp)
- **Initial color-box and milkzmq state** (`bfc4e9a` and `d7db79c`). Initial color-box bounds and extrema are zero on both the local and remote viewer. The milkzmq decoder fix initialized bytes per pixel before the first frame and set it when publishing a decoded frame. [Color-box state](../../src/common/rtimvBase.hpp) · [milkzmq source state](../../src/common/images/mzmqImage.hpp)

## Performance follow-up

- **Unchanged FITS directory frames** (`2c34bc7`). Polling reports a frame update only when it loads a plane. This avoids rerunning calibration, statistics, recoloring, and JPEG encoding while paused. Regression coverage checks repeated polling and resuming playback. [Directory refresh](../../src/common/images/fitsDirectory.cpp) · [Regression test](../../tests/common/rtimvFitsDimensions_test.cpp)
- **Scanline recolor writes** (`705e93b`). The shared recolor loop now writes indexed pixels and saturation highlights one scanline at a time. The regression test covers padded rows and checks that recoloring preserves earlier image snapshots. [Recolor loop](../../src/common/rtimvBase.cpp) · [Regression test](../../tests/common/rtimvBase_globalStats_test.cpp)
- **JPEG encoding workers** (`c7f0bd0`). The server captures pixels, quality, and reply metadata on the Qt owner thread and encodes each snapshot on a shared pool. One encode per session and a server-wide worker limit bound the number of snapshots. Sessions waiting for capacity retain only their pending requests. [Encoder](../../src/server/rtimvJpegEncoder.cpp) · [Server render](../../src/server/rtimvServerThread.cpp) · [Regression test](../../tests/server/rtimvServerJpeg_test.cpp)

### Recolor writes

Two runs on an Intel Core i9-12900HK with Qt 6.10.2 and GCC 15.2 (`-O3`) used 35 timed passes per method and case after warmup. Both methods used the same synthetic indexed images, Jet palette, and stretch functions. They produced identical pixel indices, palettes, and display masks, including at an odd width with row padding. The timings cover recoloring and the saturation overlay.

| Frame | Stretch | Median `setPixel` (ms) | Median `scanLine` (ms) | Speedup |
| --- | --- | ---: | ---: | ---: |
| 513 × 511 | Flat with saturation | 1.42–1.49 | 0.19–0.20 | 7.4× |
| 1024 × 1024 | Linear | 7.38–7.45 | 2.12–2.15 | 3.5× |
| 1024 × 1024 | Linear with saturation | 7.87 | 2.49–2.50 | 3.2× |
| 1024 × 1024 | Log with saturation | 18.78–18.91 | 12.74–12.86 | 1.5× |
| 2048 × 2048 | Linear with saturation | 32.24–32.30 | 9.87–9.93 | 3.3× |
| 2048 × 2048 | Log with saturation | 76.33–76.64 | 51.97–51.98 | 1.5× |

### JPEG encoding

On the same system, two runs used 30 timed batches per case after warmup. The harness compared inline Qt JPEG encoding under a per-stream lock with taking a shallow `QImage` snapshot under that lock and encoding it on a bounded `QThreadPool`. Each simulated stream submitted one frame per burst. Batch time includes dispatch, encoding to a `QBuffer`, copying the payload, and posting completion back to the Qt event loop. All configurations produced byte-identical JPEGs.

| Frame and JPEG quality | Streams | Inline median (ms) | 1 worker (ms) | 2 workers (ms) | 4 workers (ms) |
| --- | ---: | ---: | ---: | ---: | ---: |
| 1024 × 1024, quality 50 | 1 | 2.30–2.32 | 2.45–2.46 | | |
| 2048 × 2048, quality 50 | 1 | 9.43–9.98 | 9.88–9.98 | | |
| 1024 × 1024, quality 50 | 4 | 9.68–9.80 | 9.84–9.95 | 5.34–5.40 | 2.91–2.93 |
| 2048 × 2048, quality 50 | 4 | 41.29–41.70 | 40.51–40.69 | 21.21–21.27 | 10.98–11.03 |
| 2048 × 2048, quality 85, higher noise | 4 | 79.63–80.12 | 79.14–79.47 | 40.86–41.10 | 21.30–21.43 |

A 1 ms Qt timer measured event-loop responsiveness. For four 2048 × 2048 streams at quality 50, the 95th percentile of the longest gap per batch was 42.9–43.5 ms inline, 1.9 ms with one worker, 1.8–1.9 ms with two, and 1.3–3.8 ms with four. In a separate snapshot test, the first write to a shared image triggered a copy and left the snapshot intact. Median copy time was 0.036 ms at 1024 × 1024 and 0.142–0.147 ms at 2048 × 2048.

These measurements use synthetic frames. Recolor timings exclude calibration and adaptive mask calculations. The JPEG harness excludes gRPC, SSH, and sustained live image updates.

### Server loopback check

Eight independent gRPC clients each requested 20 JPEGs from a separate synthetic 2048 × 2048 FITS source using the production server. Each client alternated quality 50 and 65 to request fresh encodes. Two runs per worker count delivered all 160 frames with matching quality and image metadata. The frame cycle includes the quality RPC and image request.

| JPEG workers | Aggregate frames/s | 95th-percentile frame cycle (ms) |
| --- | ---: | ---: |
| 1 | 84–85 | 99–100 |
| 4 | 272–286 | 32–35 |

This comparison uses the asynchronous encoder in both configurations. It includes loopback gRPC traffic and uses static source pixels. Live-source throughput and SSH link limits still depend on the deployment.

## Baseline validation

The Qt 6 build succeeded. Two full CTest runs with loopback networking each passed 20 of 21 tests. The first run aborted in `rtimvColorBox_clientGui`, which passed six isolated reruns. The second aborted in `rtimvGlobalStats_clientStartupGui`. Both core dumps show `grpc_cq_internal_unref` during client test teardown with gRPC 1.51.1. See [gRPC client shutdown](#grpc-client-shutdown).

## gRPC client shutdown

An `ImagePlease` callback finished its tracked work while the gRPC callback closure still owned the request's `ClientContext`. The context kept a shared reference to the channel. Viewer teardown could release the stub before gRPC dropped the closure, leaving the polling thread to destroy the last channel reference. In the captured trace, channel destruction called `ReleaseCallbackAlternativeCQ` on that queue's own `nexting_thread`. The thread tried to join itself, destroyed the queue, then returned to polling it. The next queue release hit the assertion. [gRPC context ownership](https://github.com/grpc/grpc/blob/v1.51.1/src/cpp/client/client_context.cc#L114-L120) · [gRPC callback cleanup](https://github.com/grpc/grpc/blob/v1.51.1/include/grpcpp/support/callback_common.h#L103-L118) · [gRPC polling queue teardown](https://github.com/grpc/grpc/blob/v1.51.1/src/cpp/common/completion_queue_cc.cc#L50-L114)

The fix (`ceb2b73`) transfers each context into its tracked callback so context destruction completes before client shutdown can release the stub. This covers images, connection and image-name RPCs, info, ages, and global statistics. The regression retains a completed request after callback return and checks that it has released its context. [Client callback](../../src/server/rtimvClientBase.cpp) · [Regression test](../../tests/client/rtimvClientBase_async_race_test.cpp)

On gRPC 1.51.1, the trace detected queue destruction on a polling thread in two of six GUI test runs before the fix, including one run that aborted. After the fix, all 15 traced GUI runs passed with zero such events. All 23 CTest tests also passed.
