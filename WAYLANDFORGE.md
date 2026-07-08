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

Current Tyrian action mapping:

- WaylandForge `A` / keyboard `Z`: front fire / Space
- WaylandForge `B` / keyboard `X`: rear weapon mode / Return
- WaylandForge `C` / keyboard `C`: left sidekick / Left Ctrl
- WaylandForge `X` / keyboard `A`: right sidekick / Left Alt
- WaylandForge `Y` / keyboard `S`: extra front fire alias
- WaylandForge `Z` / keyboard `D`: extra rear weapon alias

Audio is sent to `waylandforge-audiod` over a separate Unix socket. Start the
daemon first, then start this process with `OPENTYRIAN_WFCORE=1`. The default
audio socket is `/tmp/waylandforge-audio.sock`; override it with
`WFAUDIO_SOCKET`.

The core sends bounded `WFAU` PCM messages:

- `uint32` magic: `WFAU`
- `uint16` version: `1`
- `uint16` format: `1` = F32LE
- `uint32` sample rate: `48000`
- `uint16` channels: `2`
- `uint16` reserved
- `uint32` frame count
- `uint32` payload byte count
- interleaved stereo float payload

## Build

```sh
make WITH_NETWORK=false
```

The Tyrian data files are not committed.

## Headless Smoke Test

```sh
cd /home/nichlas/WaylandForge/tools/waylandforge-audiod
make
./waylandforge-audiod
```

In another terminal:

```sh
OPENTYRIAN_WFCORE=1 \
SDL_VIDEODRIVER=dummy \
OPENTYRIAN_WFEX_PATH=/tmp/waylandforge-opentyrian-test.wfex \
./opentyrian
```

Expected stderr includes:

```text
WF core audio enabled: 48000 Hz F32 stereo WFAU
WF core audio socket connected: /tmp/waylandforge-audio.sock
```
