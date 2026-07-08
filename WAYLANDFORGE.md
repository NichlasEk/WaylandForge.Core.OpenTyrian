# WaylandForge OpenTyrian Core

This repository is a local WaylandForge core experiment based on OpenTyrian.

It is intentionally a separate GPL program. WaylandForge starts it as an
external process and communicates over a Unix domain socket instead of linking
OpenTyrian code into the host.

## Protocol

WaylandForge creates `WFCORE_SOCKET` and starts this process with
`OPENTYRIAN_WFCORE=1`.

The core sends bounded video frames as `WFEX` messages:

- `uint32` magic: `WFEX`
- `int32` width
- `int32` height
- `int32` stride in pixels
- `uint64` frame index
- `int32` payload byte count
- `int32` reserved
- ARGB8888 payload

The host sends input state as `WFIN` messages:

- `uint32` magic: `WFIN`
- `int32` header size
- `uint32` Saturn-style button bits
- `uint32` reserved
- `uint64` last frame index
- `uint64` reserved

Audio is not implemented yet. The intended next step is bounded PCM chunks on
the same socket rather than a growing file.

## Build

```sh
make WITH_NETWORK=false
```

The Tyrian data files are not committed.
