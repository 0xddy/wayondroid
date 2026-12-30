<div align="center">

# 🌿 Wayondroid

**Waydroid on Android: a second Android inside an ordinary app, without root.**

[![License: GPL-3.0](https://img.shields.io/badge/license-GPL--3.0-blue.svg)](LICENSE)

</div>

Wayondroid boots Waydroid's arm64 Android images inside a normal Android app
on a stock, unrooted phone. There is no VM and no kernel module: the guest's
own `init`, `zygote`, `system_server`, SurfaceFlinger and apps run as the app's
processes, on the **wayondroid-runtime** userspace container runtime (the
`runtime/` submodule) and its userspace binder.

> **Status: alpha.** The app is arm64-v8a only. The runtime is validated on
> the host against a LineageOS 23.2 (Android 16) rootfs; on-device testing is
> in progress.

## What works

| Area | State |
|---|---|
| Boot | Waydroid arm64 images boot to a usable home screen without root |
| Display | Guest frames go to the screen through a shared `vinefb` buffer (CPU rendering) |
| Input | Multi-touch, keys, text input. The phone's volume keys control the guest while its screen is open |
| Audio | Guest playback through the phone's speakers (a PulseAudio server for Waydroid's audio HAL, played with AAudio) |
| Network | The guest is online through the phone's connection |
| Storage | Shared storage (`/sdcard`) is mounted: the Files app, file and photo pickers work |
| Google apps | GAPPS images run Google Play services |
| Memory | The guest kills its cached apps when it goes over the instance's RAM setting or the phone runs low |
| Per instance | RAM, storage size, frame rate (up to the phone's refresh rate) and resolution |
| App | Material You UI, multiple instances and settings |

## Requirements

- An arm64-v8a phone. The app and the runtime are built for arm64 only.
- Android 8.0 and newer.
- Plenty of free RAM: the guest is a whole Android, GAPPS more so.
- Storage: the downloaded OTA zips, plus about twice the image size per
  instance (images plus the extracted rootfs), plus what the guest writes.

## Getting a ROM

Wayondroid reads Waydroid's OTA channels directly. On the **ROMs** tab, set:

- **System OTA URL**:
  `https://ota.waydro.id/system/lineage/waydroid_arm64_only/VANILLA.json`
  (or `.../GAPPS.json` for Google apps)
- **Vendor OTA URL**:
  `https://ota.waydro.id/vendor/waydroid_arm64_only/MAINLINE.json`

Tap **Fetch latest**: the app reads the newest release from each JSON, shows the
resolved LineageOS/Android version, and downloads both image zips in parallel,
verifying the SHA-256 in each JSON. Then open the ROM and create an instance.
The URLs are saved, so custom OTA mirrors and other `waydroid_arm64_only`
channels can be used too.

The first boot extracts the images and compiles every app, so it takes a few
minutes; later boots are much faster.

## Building

```sh
git submodule update --init --recursive
./gradlew :app:assembleDebug
```

Needs the Android SDK and NDK. Gradle builds the runtime from `runtime/` with
the NDK (`runtime/build-android.sh`) and packages `libwayondroid_runtime.so`
and `libwayondroid_binderd.so` next to `libvine_helper.so`, `libvine_wl.so`,
`libvine_pulse.so` and the other native helpers. The app is arm64-v8a only;
the old GPU prebuilt libraries are no longer needed.

On an aarch64 build host whose Maven AAPT2 is x86_64, point Gradle at the
SDK's aarch64 AAPT2:

```sh
./gradlew :app:assembleDebug \
    -Pandroid.aapt2FromMavenOverride=$ANDROID_HOME/build-tools/37.0.0/aapt2
```

App unit tests: `./gradlew :app:testDebugUnitTest`.
Host helper tests: `app/src/main/cpp/tests/native/run_rootless_tests.sh`
(needs `mke2fs` and zlib) and `run_tests.sh` for the display code.

## How it works

```
Wayondroid app (one app uid, no root)
├─ UI, instance manager, display (VineRuntime → Surface)
└─ libvine_helper.so
     ├─ vine_wl       Wayland server for Waydroid's hwcomposer → shared vinefb
     ├─ vine_pulse    PulseAudio server → AAudio
     └─ libwayondroid_runtime.so (runtime/ submodule)
          ├─ binderd   binder, hwbinder and vndbinder in userspace
          └─ guest: servicemanager, SurfaceFlinger, zygote64,
             system_server, apps
```

- **wayondroid-runtime** traps selected guest syscalls with an in-process
  `svc #0` patcher and a seccomp SIGSYS fallback; the rest run natively. It
  emulates root identities, mounts, `/proc`/`/sys`, devices, network, fake BPF
  maps, and provides the userspace binder.
- The helper starts the runtime with `--bind <data>:/data` and
  `--bind <run>:/run/user/1000`; the runtime's supervisor owns the guest
  process group and its binder daemon.
- Inside the guest, small stand-ins replace what apps can't do: `vine_lmkd`
  (memory killer), a vold shim (shared storage without FUSE) and a gralloc
  shim.
- Display and audio stay in the app: `vine_wl` and `vine_pulse`.
- The old root engine (su/namespaces/loop mounts), QEMU 32-bit emulation,
  Shizuku, GPU acceleration (gfxstream), app shortcuts and snapshots have been
  removed. The `rom/` directory keeps the HWC headers used by `vine_wl` (and
  the old `.vrom` packager for reference).

## Known limitations

- arm64-v8a only; 32-bit guest apps don't run.
- CPU rendering only; there is no GPU acceleration.
- No snapshots and no home-screen shortcuts to guest apps.
- The first boot extracts the images and compiles apps, so it takes a few
  minutes.
- Some guest services log nonfatal errors while booting (for example
  settings-provider timeouts); the system still completes boot.
- Every guest app is a process of Wayondroid, so the phone's memory is shared:
  close other heavy apps for a smoother guest.

## License

Wayondroid is licensed under the GNU General Public License v3.0, see
[LICENSE](LICENSE). The `runtime/` submodule is also GPL-3.0.

| Component | License | Use |
|---|---|---|
| [Waydroid](https://github.com/waydroid/waydroid) / [LineageOS](https://lineageos.org/) images | Apache-2.0 and others | Guest ROM |
| [wayondroid-runtime](runtime/) | GPL-3.0 | Rootless container runtime |
| [Jetpack Compose](https://developer.android.com/jetpack/compose), [Hilt](https://dagger.dev/hilt/), [Room](https://developer.android.com/training/data-storage/room) | Apache-2.0 | App |

## Credits

- **[Waydroid](https://github.com/waydroid/waydroid)**: the container-ready
  Android images and hwcomposer this builds on
- **TAWC** (Tess's Android Wayland Compositor): the earlier rootless runtime
  and display work this replaced
- **[Anbox](https://github.com/anbox/anbox)** and
  **[redroid](https://github.com/remote-android/redroid-doc)**: earlier
  Android-in-a-container work
- **AOSP**, Wayland and AAudio: the platform pieces underneath
