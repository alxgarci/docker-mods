# Plex H.265 low-power encoding for Intel

A community Docker Mod for [LinuxServer Plex](https://docs.linuxserver.io/images/docker-plex/) that selects Intel VDEnc for HEVC hardware encoding. It passes `-low_power 1` to Plex’s `hevc_vaapi` encoder when Plex selects an Intel iHD render device. The setting applies to HEVC output regardless of the input codec, resolution, or filters.

## Install

Use `lscr.io/linuxserver/plex` on a Linux x86-64 host with a supported Intel GPU. Pass `/dev/dri` through to Plex, and enable hardware-accelerated encoding and HEVC output in the Plex transcoder settings. The GPU and its iHD driver need to support the requested HEVC profile in low-power mode.

Add the following to your existing Plex service and recreate its container. Keep your existing `/config` and media mounts.

```yaml
services:
  plex:
    image: lscr.io/linuxserver/plex:latest
    environment:
      DOCKER_MODS: ghcr.io/alxgarci/mods:plex-h265-low-power
    devices:
      - /dev/dri:/dev/dri
```

Separate multiple mods with `|`. If migrating from the standalone script, remove its `/custom-cont-init.d` mount or its `10-plex-vdenc` entry before recreating Plex. The mod uses its own startup hook and requires no activation file. [LinuxServer Docker Mods](https://github.com/linuxserver/docker-mods)

The startup log shows `[plex-h265-low-power] Intel HEVC VAAPI wrapper ready.` During an eligible transcode, the `Plex Transcoder` command line should include `hevc_vaapi` and `-low_power 1`.

## Why it helps

Intel's standard HEVC VAAPI path can use Render/3D for some encoding work. VDEnc moves that work to the dedicated Video engine, leaving more graphics capacity available. It can improve real-time throughput when the standard encoder saturates Render/3D. Other workloads can still contend for the Video engine. [Intel Media Driver](https://github.com/intel/media-driver#decodingencoding-features)

The approach came from **simon_225** on the Plex forum. On an Intel N100, their AV1-to-HEVC test at 20 Mbps went from **0.4–0.8×** to **2.1–2.5×**, with nearly identical SSIM for that clip. On another Intel N100, a short 4K Main10 sample went from **0.78×** to **1.81×** at the same target bitrate. In that server's Plex playback, the Video engine took the load and Render/3D dropped to near idle. Gains depend on the input, other processing, and available GPU capacity. [Original VDEnc report and comparison](https://forums.plex.tv/t/use-low-power-vdenc-mode-for-intel-va-api-hevc-hardware-encoding/946326)

## Behaviour and removal

- The mod runs after the Plex updater and before Plex starts. It keeps the original transcoder in the container and uses the installed Plex version and iHD driver. Eligibility is checked against the selected Intel render device and the encoder arguments on each job.
- Direct Play, video copy, H.264, software encoders, and explicit `-low_power` arguments follow Plex’s normal path. Each eligible job starts with VDEnc.
- For Plex’s MPEG-TS `media-*.ts` segmented jobs, a recognized encoder error before any segment is created triggers one retry with the standard encoder. After a segment has been created, a failed job ends and the client may need to reopen playback. Other output formats use Plex’s normal error handling. A failure applies only to that job.
- To remove the mod, remove its entry from `DOCKER_MODS` and recreate the container from the LinuxServer image. The wrapper and its backup live in that container’s writable layer. The mod stores nothing in `/config`.

## Build

```sh
docker build --platform linux/amd64 --provenance=false -t plex-h265-low-power:local .
```

The image contains a single layer for the LinuxServer mod loader. The static recovery helper is compiled from [source](src/supervisor.c) during the image build.
