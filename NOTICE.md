# Licenses of TOTKDroid

- **TOTKDroid's own code is MIT** ([LICENSE](LICENSE)), as are LAS Recomp's, LASRecompAndroid's and
  BOTWRecompAndroid's, which it builds on.
- **Except one folder, GPL-3.0-or-later:** [`runtime/nvn/vulkan/lsfg/`](runtime/nvn/vulkan/lsfg/LICENSE.md) holds Lossless
  Scaling frame generation (LSFG). It is a C port of [Eden](https://git.eden-emu.dev/eden-emu/eden)'s, which is based on
  [lsfg-vk](https://github.com/PancakeTAS/lsfg-vk), taken from Swap2-Native.
  - Files: `lsfg.h`, `lsfg_chain.c`, `lsfg_dll.c`, `lsfg_pacer.c`, plus TOTKDroid's adapter `lsfg_host.h`. All carry
    `SPDX-License-Identifier: GPL-3.0-or-later`, with [COPYING](runtime/nvn/vulkan/lsfg/COPYING).
  - The glue that calls it, `runtime/nvn/vulkan/framegen.c`, is MIT.
- **An APK built with LSFG is GPL-3.0-or-later as a whole.** This is the default build (CMake `TOTK_LSFG`, Gradle
  property `totkLsfg`). It is a combined work of the MIT files and the GPL folder. Whoever passes such an APK on must
  offer its complete source: this repository at the commit of the release.
  - `./gradlew assembleRelease -PtotkLsfg=false` builds an APK without the folder, MIT as a whole. In that APK the setting
    says "not in this build".
- **Lossless Scaling's shaders are never included.** The app reads them at run time from the player's own copy of
  `Lossless.dll` (Lossless Scaling, proprietary, sold on Steam). The DLL is not part of this repository or of any APK.
  The app looks for it in `LSFG/`, `Download/`, `Documents/Emulation/bios/`, `Switch2/` and the root of the phone's
  storage, and in the app's data folder.
- **Qualcomm's QNN runtime** (AI Engine Direct), for S2NSR and S2NFG on the Snapdragon NPU: only an APK built with
  `-PtotkQnn` carries it, in `assets/qnn/`: `libQnnHtp.so`, `libQnnHtpPrepare.so` and the Hexagon v73 / v75 / v79 / v81
  stubs and skeletons of the SDK, unmodified and in object code. It is proprietary, Copyright (c) Qualcomm Technologies,
  Inc. and/or its subsidiaries, under Qualcomm's AI Stack License, whose text is in the same folder
  (`assets/qnn/QNN-LICENSE.pdf`): it is distributed as incorporated in this application and may not be passed on apart
  from it. It is not in this repository.
  - Only the NPU helper, `libs2nsr.so` (`android/s2nsr`, this repository's own code, MIT), loads it, in a process of its
    own (`:npu`, `S2nsrService`). The game's process, which has the GPL folder above, never does: the two are separate
    programs that exchange messages and buffer descriptors over a Unix socket (`runtime/nvn/vulkan/s2nsr_proto.h`).
  - The trained weights in `assets/npu/` (with `-PtotkNpuWeights`) are networks this project trained on frames of the
    game. They are not in this repository either.
- **Third-party code** keeps its own license, listed in [README.md](README.md#credits).
- **Ideas and layouts from [totk-android](https://github.com/AurelioB/totk-android)** (AurelioB, MIT): the HD rumble
  mixing in `runtime/hle/input.c` (two bands to one strength, the silence threshold, the 250 ms stale value) follows its
  `runtime/rumble_mix.h` and `runtime/hid_feedback.c`. The 3D reverb and the auxiliary buffer in
  `runtime/services/audio_reverb3d.inc` are adapted from its `games/totk/runtime/audio_reverb.c` and
  `audio_mixer.c` (Copyright (c) 2026 MacNativeGames contributors, MIT), whose reverb network is based on
  Ryujinx.Audio's Reverb3d (Copyright (c) Ryujinx Team and Contributors, MIT). The software keyboard in
  `runtime/hle/swkbd.c` (the argument layout, the UTF-16 / UTF-8 answer, the disabled keys and the cancel result)
  follows its `games/totk/runtime/swkbd_host.c` (Copyright (c) 2026 MacNativeGames contributors, MIT). The optional
  rendering reductions in `runtime/native.c` (shadow map size, the game's FXAA, the render far plane) use the sites
  its `games/totk/runtime/game_patches_v143.c` found (same copyright, MIT).
- **From [totk-pc-recomp](https://github.com/valentderah/totk-pc-recomp)** (MIT, Copyright (c) 2026 Valiantsin Dzerakh):
  the touch camera in `runtime/hle/cam_direct.c` is adapted from its `runtime/mouse_direct.c` (read at 889da4e; the hook
  sites of game 1.4.3, the camera modes' table, the free camera's and Recall's handling, the shake), whose mouse camera
  works with rates from Weeping of the Empire's (https://github.com/daniel-madrid-07/weeping-of-the-empire, MIT).
- **From [Savage Wind Recomp](https://github.com/Revivedx/SavageWindRecomp)** (MIT, Copyright (c) 2026 Revivedx and the
  Savage Wind Recomp contributors; Copyright (c) 2026 Peiikai), its `mali-fixes` branch (StonedEdge): the low bits of
  16 / 8-bit integer colour targets on Mali (`rt_kind_key` in `runtime/nvn/vulkan/exec.c`, the narrow outputs in
  `runtime/nvn/maxwell/translate.c`; its 9950b9e, through BOTWRecompAndroid 86ac04d), the pass barriers held to
  fragment work (`frag_barrier_on`, its 8defa9b), the colour targets a pass doesn't draw into left out of it
  (`det_tab`, its 087f2c5), and the GPU's load and clock through devfreq in `runtime/ui/perf_overlay.mm` (its 9dadb24).
