# Code Review and Remediation Plan

The review covers the local viewer, image sources, and gRPC client and server at baseline `9074492`. It focuses on correctness, memory safety, concurrency, and frame-processing costs. The client and server continue to use SSH tunnels. Login security is outside scope.

## High-priority fixes

Each item is a separate code commit.

1. **Control-panel numeric formatting.** Fixed-width `sprintf` calls can overrun stack buffers with large pixel or scale values. Use dynamic Qt strings and ensure normalized slider positions are finite and bounded before converting them to integers. [Control panel](../../src/gui/rtimvControlPanel.cpp)
2. **milkzmq frame validation.** The decoder trusts its payload length and frame dimensions, reads potentially unaligned fields, and ignores XRIF errors. Validate the format and byte counts, check decoder results, and publish only successfully decoded frames. [milkzmq reader](../../src/common/images/mzmqImage.cpp)
3. **milkzmq receiver lifetime.** The destructor races the receiver, destroys its ZeroMQ context before the worker exits, and leaves a joinable thread. The frame buffer also has mismatched array allocation and deletion. Stop and unblock the worker, join it before destroying resources, and give the buffer RAII ownership. [milkzmq reader](../../src/common/images/mzmqImage.cpp)
4. **Server idle retirement.** A handler can acquire a raw session pointer after the reaper's activity check and before erasure. Recheck the session and activity under the exclusive registry lock, and protect active handlers and reactors from retirement. [Server](../../src/server/rtimvServer.cpp)
5. **Server frame and region concurrency.** Pixel lookup can race an image resize. Stats calculations modify a shared vector under shared locks, and related RPC handlers mutate processing state from gRPC threads. Serialize image-dependent operations on the image owner thread so reads and region results use a consistent frame. [Base image pipeline](../../src/common/rtimvBase.cpp) · [Server handlers](../../src/server/rtimvServer.cpp)
6. **FITS dimensions and allocation sizes.** The readers assume a second axis and supply three-element coordinate arrays to CFITSIO regardless of the actual axis count. Validate supported dimensions and check products before allocating buffers or forming pixel offsets. [FITS file reader](../../src/common/images/fitsImage.cpp) · [FITS directory reader](../../src/common/images/fitsDirectory.cpp)

## Follow-up correctness issues

- A directory with one FITS file never displays its first frame. The single-file reader rejects existing `.FITS` and `.fit` files, throws if an open file disappears, and can step backward to the wrong plane because the delta is reduced against an unsigned plane count. These behaviors were confirmed with local FITS fixtures. [FITS file reader](../../src/common/images/fitsImage.cpp) · [FITS directory reader](../../src/common/images/fitsDirectory.cpp)
- With dark subtraction and masking both selected, a missing or mismatched support image can suppress the other correction. Evaluate the two corrections independently. [Calibration](../../src/common/rtimvBase.cpp)
- On stationary images, the client discards metadata accompanying timeout replies. Scale-write tracking also records the requested value as its previous value. Apply current-generation metadata independently of image bytes and acknowledge writes with a server revision. [Server replies](../../src/server/rtimvServerThread.cpp) · [Client state](../../src/server/rtimvClientBase.cpp)
- Initial image replies can read uninitialized color-box coordinates and extrema. The milkzmq bytes-per-pixel accessor reads a field the receiver never sets. Initialize absent state and publish native element size with each newly accepted frame format. [Color-box state](../../src/common/rtimvBase.hpp) · [milkzmq source state](../../src/common/images/mzmqImage.hpp)

## Performance follow-up

- An unchanged directory containing multiple FITS files reports a new image every poll. Report an update only when a frame is loaded or changes. This also avoids rerunning calibration, statistics, recoloring, and JPEG encoding while paused. [Directory refresh](../../src/common/images/fitsDirectory.cpp)
- JPEG encoding runs on the shared Qt event loop while the calibration lock is held. Benchmark immutable frame snapshots with bounded encoding workers, and measure scanline writes in place of per-pixel `QImage::setPixel` calls. [Server render](../../src/server/rtimvServerThread.cpp) · [Recolor loop](../../src/common/rtimvBase.cpp)

## Baseline validation

The Qt 6 build succeeded. Two full CTest runs with loopback networking each passed 20 of 21 tests. The first run aborted in `rtimvColorBox_clientGui`, which passed six isolated reruns. The second aborted in `rtimvGlobalStats_clientStartupGui`. Both core dumps show `grpc_cq_internal_unref` during client test teardown with gRPC 1.51.1. The underlying cause is open.
