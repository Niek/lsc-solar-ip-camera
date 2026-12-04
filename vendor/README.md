# Bundled sources and tools

`tools/prepare_sd.py` assembles an SD payload offline from
`assets/camera-tools.zip`, the ONVIF templates in the source archive, and
`assets/rtsp/lsc2k-h264` for the 2K.

| Source archive | Upstream revision |
| --- | --- |
| `onvif_simple_server` | [45dbabf40](https://github.com/roleoroleo/onvif_simple_server/tree/45dbabf40bcd16e9063dff0a52a31f494a439ec1) |
| `dropbear` | [2026.94](https://github.com/mkj/dropbear/releases/tag/DROPBEAR_2026.94) |
| `smolrtsp` | [40de2491](https://github.com/OpenIPC/smolrtsp/tree/40de2491e0b3370e276f864d7b65a057a433296a) |
| `slice99` | [0.7.8](https://github.com/hirrolot/slice99/tree/v0.7.8) |
| `metalang99` | [1.13.5](https://github.com/hirrolot/metalang99/tree/v1.13.5) |
| `datatype99` | [1.6.5](https://github.com/hirrolot/datatype99/tree/v1.6.5) |
| `interface99` | [1.0.2](https://github.com/hirrolot/interface99/tree/v1.0.2) |

The original licenses are in the source archives. The camera tools also link
against the Debian bookworm toolchain's glibc, libxcrypt and Mbed TLS libraries.
The [2K archive notice](../assets/rtsp/NOTICE.md) accompanies the approved
`lsc2k-h264` binary from the original release.

## Rebuild prebuilt tools

The compile script uses local Docker images, the sources under `vendor/sources`
and the patches under `tools/patches`. It runs with networking disabled. If you
need to create the images, build them explicitly.

```sh
docker build -t lsc-tuya-mipsel-builder:bookworm -f tools/docker/mipsel-builder.Dockerfile tools/docker
docker build -t lsc-tuya-armel-builder:bookworm -f tools/docker/armel-builder.Dockerfile tools/docker
```

```sh
./tools/compile.sh 1k
./tools/compile.sh 2k
./tools/bundle_sd_tools.py
```

Use `tools/prepare_sd.py --local-build` to test local build outputs before
rebundling.
