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

Both items are open.

- An unchanged directory containing multiple FITS files reports a new image every poll. Report an update only when a frame is loaded or changes. This also avoids rerunning calibration, statistics, recoloring, and JPEG encoding while paused. [Directory refresh](../../src/common/images/fitsDirectory.cpp)
- JPEG encoding runs on the shared Qt event loop while the calibration lock is held. Benchmark immutable frame snapshots with bounded encoding workers, and measure scanline writes in place of per-pixel `QImage::setPixel` calls. [Server render](../../src/server/rtimvServerThread.cpp) · [Recolor loop](../../src/common/rtimvBase.cpp)

## Baseline validation

The Qt 6 build succeeded. Two full CTest runs with loopback networking each passed 20 of 21 tests. The first run aborted in `rtimvColorBox_clientGui`, which passed six isolated reruns. The second aborted in `rtimvGlobalStats_clientStartupGui`. Both core dumps show `grpc_cq_internal_unref` during client test teardown with gRPC 1.51.1. The underlying cause is open.
