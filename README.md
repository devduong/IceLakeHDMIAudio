# IceLakeHDMIAudio

A [Lilu](https://github.com/acidanthera/Lilu) plugin (`com.devduong.IceLakeHDMIAudio`) that enables **HDMI / DisplayPort digital audio** for **Intel Ice Lake Display Audio (`0x8086280f`)** on **macOS 26 Tahoe** alongside `SimpleHDA` and `AppleALC`, without modifying the System volume (`S/L/E`).

---

## 1. What's Working

Tested and verified on **Dell XPS 13 7390 2-in-1** (Intel Core i7-1065G7 Ice Lake, Iris Plus Graphics `0x8A52`, Realtek `ALC289` + Intel Display Audio `0x8086280f`, macOS `26.7.2` Tahoe `25G332` / Darwin `25.6.0`, OpenCore `1.0.9`, `Lilu 1.7.2`, `AppleALC 1.9.8`, `SimpleHDA 1.0.2`):

- **Panic-free boot and hotplug**: Loads cleanly in the kernel alongside `Lilu`, `AppleALC`, and `SimpleHDA` with crash-shield guards protecting `WindowServer` EDID/hotplug callbacks.
- **Native `0x8086280f` codec matching**: `IOHDACodecDevice@1F,3,2` (`IOHDACodecVendorID = 0xffffffff8086280f`) attaches to `AppleHDACodecGeneric` → `AppleHDAHDMI_DPDriver` → `AppleHDAEngineOutputDP@1F,3,2,1,3`.
- **Simultaneous DisplayPort / HDMI and analog audio**:
  - **`DisplayPort`** (`Output Source: DELL U2422H`, `48 kHz`, `2ch`, transport `DisplayPort`) appears in **System Settings → Sound → Output** and CoreAudio while **`Built-in Output` / `Built-in Input`** (`ALC289`, `layout-id = 11`) remain active.
  - Runtime telemetry on `IORegistryRoot` & `IOResources`:
    - `IceLakeHDMIAudio-Version = "1.0.8"`
    - `IceLakeHDMIAudio-KextStarted = Yes`, `PatcherReady = Yes`, `PrelinkHookRouted = Yes`
    - `IceLakeHDMIAudio-ControllerFound = Yes`, `ControllerPatched = Yes`
    - `IceLakeHDMIAudio-HDAShieldCount = 4`, `HDAShieldRouted = Yes`, `HDARouted = Yes`
    - `IceLakeHDMIAudio-Codec280FActive = Yes`, `CodecCaptured = Yes`
    - `IceLakeHDMIAudio-VendorVerb0xF81 = 3`
    - `IceLakeHDMIAudio-PathMapCount = 5`, `ValidPathsMask = 31` (`0x1f`)
    - `IceLakeHDMIAudio-InitializedPinsMask = 3408` (`0xd50` = NIDs `4, 6, 8, 10, 11`)
    - `IceLakeHDMIAudio-InitializedConvsMask = 680` (`0x2a8` = NIDs `3, 5, 7, 9`)
    - `IceLakeHDMIAudio-UnmutedPinsMask = 1024` (`0x400` = Pin `10` unmuted)
    - `IceLakeHDMIAudio-ActiveOutPinsMask = 1024` (`0x400`), `VolumeMuteHookRouted = Yes`, `WakeHookRouted = Yes`, `VolumeControlActive = Yes`, `MuteControlActive = Yes`, `UserVolumeRaw = 254`, `UserMuted = No`, `WakeRestoreCount`
    - `IceLakeHDMIAudio-BlockedNullEvents = 0`
  - Active codec hardware state verified via `iclverb dump`:
    - **Converter `0x09`**: `power = 0x0` (D0), `stream_ch = 0x20`, `fmt = 0x0031`, `dig_conv = 0x00000111` (`DigEn = 1`), `ch_count = 0x1`.
    - **Pin `0x0a` (NID `10`)**: `pin_ctl = 0x40` (`PIN_OUT = 1`), `conn_sel = 0x3` (routed to Converter `9`), `pin_sense = 0x80000000`, `amp_out_l = 0x00000000`, `amp_out_r = 0x00000000` (unmuted), `dip_xmit = 0x000000c0`.

- **Native macOS Volume Slider, Working Master Mute & S3 Sleep/Wake Recovery**:
  - `AppleHDAEngineOutputDP` exposes both a Master Volume `IOAudioLevelControl` (`vol(master) = true`, `1..254`, `-64.0..0.0 dB`) and a Master Mute `IOAudioToggleControl` (`mute(master) = true`), using real-time Q16 integer logarithmic scaling (bit-perfect passthrough at `100%`, zero FPU/SIMD instructions in kernel).
  - **Automatic S3 Sleep/Wake Hardware Recovery (`v1.0.8`)**: Restores `NID 2` (`0x781 = 0x3`), AFG/Pin `D0` power (clearing stale cached `[widget + 0x48]`), `conn_sel`, DP Audio InfoFrame DIP (`0x732 = 0xc0`), and Pin amp unmute (`0xb000`) across `performPowerRailRestore`, EDID/video power-on notifications, and `performAudioEngineStart`, preventing the post-wake silence caused by `AppleHDAFunctionGroup` running ~2.7s before `AppleIntelFramebuffer` wakes up.
  - Telemetry adds `IceLakeHDMIAudio-WakeHookRouted = Yes` and `IceLakeHDMIAudio-WakeRestoreCount`.

> [!NOTE]
> At `100%` (`UserVolumeRaw = 254`, `UserMuted = No`), audio remains 100% bit-perfect passthrough. Adjust `-iclhdmivoloff` (or `-iclhdmimuteoff`) in boot-args at any time to fall back to fixed-volume HDMI/DP output.

---

## 2. How It Works (Root Cause & Architecture)

### Why Intel Ice Lake Display Audio (`0x8086280f`) Fails Out of the Box on Tahoe

1. **`No-hda-gfx` blocks graphics/audio association**: When `No-hda-gfx` is set on `HDEF@1F,3` or `IGPU@2,0`, `AppleALC` skips injecting `"hda-gfx" = "onboard-1"`, causing `AppleHDAController::locateAssociatedGraphicsController()` to exit early.
2. **Missing `0x8086280f` support in `AppleHDA` / `SimpleHDA`**: Real Ice Lake Macs use T2 + `AppleGFXHDA.kext`, so `AppleHDA 600.2` (bundled inside `SimpleHDA 1.0.2`) only recognizes legacy Intel HDMI codecs up to `0x8086280b` (`2807`, `2808`, `2809`, `280b`).
3. **Renumbered Ice Lake Node IDs (NIDs)**:
   - **Vendor Root NID**: `2` (legacy codecs used `8`) — requires verb `0x781` with param `0x3` on NID `2`.
   - **Converter NIDs**: `3, 5, 7, 9` (legacy used `2, 3, 4`).
   - **Pin Widget NIDs**: `4, 6, 8, 10 (0x0a), 11 (0x0b)` (legacy used `5, 6, 7`).
   - **5 PathMap pairs** (matching `AppleGFXHDAFunctionGroup_8086280F`): `[4→3]`, `[6→5]`, `[8→7]`, `[10→9]`, `[11→3]`.
4. **Pin Output Amplifier defaults to Mute (`0x80`)**:
   - Ice Lake Pin Widgets (`wcaps = 0x0040778d`, `OutAmpPre = 1`) power up muted (`0x80`).
   - On Tahoe, `AppleGFXHDAWidget_8086280F::pinSetControl` sends verb `0x3` (`0xb000` to unmute when `controlVal == 0x40`, `0xb080` to mute otherwise) across pin mask `0x0d50` (`{4, 6, 8, 10, 11}`). `AppleHDAWidget_80862807` does not unmute these Ice Lake pin NIDs.
5. **`SimpleHDA` loading lifecycle on Tahoe**:
   - `AppleHDA.kext` is no longer present in `/System/Library/Extensions/` on Tahoe. `SimpleHDA` registers `AppleHDAController` and `AppleHDA` after `Lilu` finishes its initial `onKextLoad` pass, so traditional `onKextLoad` listeners never see them.

### `IceLakeHDMIAudio.kext` Architecture (`v1.0.8`)

1. **`IOService` & `IOKitPersonalities` Bootstrap**:
   - Declares `IOClass = IceLakeHDMIAudio`, `IOProviderClass = IOResources`, `IOResourceMatch = IOKit` in `Info.plist` together with `KMOD_EXPLICIT_DECL` (`_start`/`_stop` from `libkmod`) so XNU invokes `IceLakeHDMIAudio_kern_start` during boot.
2. **Tahoe `SimpleHDA` Interception via `OSKext::withPrelinkedInfoDict` (`lilu.onPatcherLoad`)**:
   - Resolves `_PE_get_kc_slide` and `__ZN6OSKext21withPrelinkedInfoDictEP12OSDictionaryb7kc_kind` in the kernel.
   - When `SimpleHDA` registers `com.apple.driver.AppleHDAController` or `com.apple.driver.AppleHDA`, reads `_PrelinkExecutableLoadAddr` / `_PrelinkExecutableSize` and parses `LC_SYMTAB` directly from the in-memory Mach-O at `unslidAddr + PE_get_kc_slide(0)` **before** XNU strips `_Prelink*` keys and slides symbol entries.
   - Keeps `lilu.onKextLoad` as an idempotent fallback for non-Tahoe systems.
3. **Two-Phase Atomic Commit**:
   - **Staging (`AppleHDAController`)**: Locates `gCodecDescriptions` (`0x80862807`, via `__ZL18gCodecDescriptions` or stride-`0x18` pattern scan) and stores `gPendingControllerSlot` without writing yet.
   - **Phase A — Crash-Shield Hooks (`AppleHDAHDMI_DPDriver`)**: Routes 4 methods (`message`, `handleValidEDIDAction`, `handleInvalidEDIDAction`, `handleVideoFormatChangeAction`) to return `kIOReturnNotReady` early if `mWorkLoop (+0x88)`, `mCodec (+0x158)`, `mFunctionGroup (+0x160)`, or the argument pointer is `NULL`, preventing `WindowServer` page faults (`CR2 = 0x0`).
   - **Phase B — Ice Lake `0x8086280f` Hooks (6 × 5-byte `routeFunctionShort` jumps)**:
     - `AppleHDAFunctionGroupFactory::createAppleHDAFunctionGroup` & `AppleHDAWidgetFactory::createAppleHDAWidget`: maps `0x8086280f` to the `80862807` classes and isolates state by `gActive280FFunctionGroup`.
     - `applyCodecSpecificHardwareInitialization`: sends verb `0x781(0x3)` to Vendor Root **NID `2`** and reads back `0xf81`.
     - `constructPathMapByDiscovery`: validates widgets via `getWidgetWithNodeID` (`vtable +0x218`) and registers the 5 Ice Lake paths `[4→3], [6→5], [8→7], [10→9], [11→3]`.
     - `performWidgetInitialization`: sends `0x70d`/`0x73e`/`0x73f` to converters `{3, 5, 7, 9}`, replaces `mConnectionList (+0xf0)` with `{3, 5, 7, 9}`, and assigns per-pin defaults (`setConnectionSelectNodeID` + distinct `pinConfig` `0x18560010`..`0x18560050`) on pins `{4, 6, 8, 10, 11}`.
     - `pinSetControl`: calls base `AppleHDAWidget::pinSetControl`, then sends verb `0x3` (`0xb000` when active and not user-muted, `0xb080` otherwise) for pin mask `0x0d50` while tracking `gActiveOutPinsMask`.
   - **Phase B2 — Native Master Volume, Mute & Safe PCM Scaling (`AppleHDAEngineOutputDP` + `AppleHDAEngine`)**:
     - Routes `initHardware`, `intialiseMCCSControls`, `changeMuteHandler`, `changeVolumeHandler`, `broadcastMuteToControlsWithBinding`, `broadcastVolumeToControlsWithBinding`, and `AppleHDAEngine::clipOutputSamples` to expose native Master Volume (`+0x450 = 1`) and Master Mute (`+0x453 = 1`) controls while bypassing MCCS I2C timers.
     - Applies 256-entry Q16 fixed-point logarithmic attenuation (`kVolumeGainQ16`, vectorization disabled -> zero `%xmm/%ymm/%zmm` instructions) for LPCM signed little-endian 16/32-bit streams (`100%` passthrough at `raw >= 254`, `bzero` silence + verb `0x3` mute at `muted || raw <= 1`), automatically falling back to untouched passthrough on any non-matching stream or hook failure.
   - **Phase B3 — Automatic S3 Sleep/Wake & Engine Start Recovery (`performPowerRailRestore` + `performAudioEngineStart` + pre-EDID/Pin guards)**:
     - Routes `AppleHDAFunctionGroup_80862807::performPowerRailRestore` and `AppleHDAEngine::performAudioEngineStart` (non-fatal) and runs `ensureIceLakeCodecWakeState` before `handleValidEDIDAction`, `handleVideoFormatChangeAction`, and `pinSetControl(0x40)` so Vendor Root `NID 2` (`0x781 = 0x3`), AFG/Pin `D0` power (clearing stale cached `[widget + 0x48]`), `conn_sel`, DP Audio InfoFrame DIP (`0x732 = 0xc0`), and unmute (`0x3, 0xb000`) are restored whenever hardware resets across S3 Sleep/Wake or idle D3 power-down.
   - **Phase C — Controller Commit**: Writes `*gPendingControllerSlot = 0x8086280f` under `MachInfo::setKernelWriting` **only after** all 4 crash shields and all 6 Ice Lake hooks succeed.
4. **Userland Verb Diagnostics (`setProperties` + `iclverb`)**:
   - `IceLakeHDMIAudio::setProperties` accepts a 64-bit `ICLVerbs` array (`(nid << 32) | (verb << 16) | param`, up to 256 verbs, `nid <= 0x0b`), executes them on the codec `WorkLoop` (`executeVerb` at `vtable +0x868`), and publishes results in `ICLVerbResults`.

---

## 3. Setup & Build Guide

### Repository Layout

- `IceLakeHDMIAudio.cpp`: Core Lilu plugin implementation (`SimpleHDA` prelink hook, `0x8086280f` routing, crash shields, telemetry, and `setProperties`).
- `LiluMinimal.hpp`: Minimal ABI-compatible `Lilu 1.7.2` declarations (no full Lilu SDK checkout required).
- `Info.plist`: Kext bundle metadata (`com.devduong.IceLakeHDMIAudio`), `IOKitPersonalities`, and `OSBundleLibraries`.
- `tools/iclverb.c`: Userland CLI to read/write HDA codec verbs (`iclverb dump`, `iclverb eld <pin>`, `iclverb <nid> <verb> <param>`).
- `tools/ca-devices.swift`: CoreAudio device enumerator showing stream count and volume control flags.

### Building from Source

Requires Xcode or Xcode Command Line Tools (`xcrun clang++`, `xcrun clang`, `xcrun swiftc`):

```bash
SDK="$(xcrun --show-sdk-path)"
KERNEL_INC="$SDK/System/Library/Frameworks/Kernel.framework/Headers"

mkdir -p build/IceLakeHDMIAudio.kext/Contents/MacOS

# 1. Compile kernel object (x86_64)
xcrun clang++ \
  -arch x86_64 -mmacosx-version-min=11.0 -isysroot "$SDK" -I"$KERNEL_INC" \
  -mkernel -DKERNEL -DKERNEL_PRIVATE -DAPPLE -DNeXT \
  -fno-builtin -fno-exceptions -fno-rtti -fno-common -fno-stack-protector \
  -Wall -Wextra -Werror -O2 -std=c++17 \
  -c IceLakeHDMIAudio.cpp -o build/IceLakeHDMIAudio.o

# 2. Link KEXT bundle & copy Info.plist
xcrun clang++ \
  -arch x86_64 -mmacosx-version-min=11.0 -isysroot "$SDK" \
  -Xlinker -kext -nostdlib -lkmodc++ -lkmod -Wl,-undefined,dynamic_lookup \
  build/IceLakeHDMIAudio.o -o build/IceLakeHDMIAudio.kext/Contents/MacOS/IceLakeHDMIAudio

cp Info.plist build/IceLakeHDMIAudio.kext/Contents/Info.plist
plutil -lint build/IceLakeHDMIAudio.kext/Contents/Info.plist

# 3. (Optional) Build userland diagnostic tools
xcrun clang -O2 -Wall -Werror -framework IOKit -framework CoreFoundation \
  tools/iclverb.c -o build/iclverb
xcrun swiftc -O tools/ca-devices.swift -o build/ca-devices
```

### OpenCore Configuration (`config.plist`)

1. **Enable `hda-gfx` injection in `DeviceProperties -> Add`**:
   - Remove `No-hda-gfx` from both `PciRoot(0x0)/Pci(0x1F,0x3)` (`HDEF`) and `PciRoot(0x0)/Pci(0x2,0x0)` (`IGPU`) so `AppleALC` injects `"hda-gfx" = "onboard-1"`.
2. **Add `IceLakeHDMIAudio.kext` to `EFI/OC/Kexts/` and `Kernel -> Add`**:
   - Place `IceLakeHDMIAudio.kext` **after `Lilu.kext` and `AppleALC.kext`** and **before `SimpleHDA.kext`**.
   - Recommended settings: `Arch = x86_64`, `Enabled = true`, `MinKernel = 25.0.0`, `MaxKernel = 25.99.99` (for macOS 26 Tahoe).
3. **Supported Boot-args**:
   - `-iclhdmioff`: Immediately disables all patches at boot (emergency OpenCore rollback).
   - `-iclhdmivoloff` / `-iclhdmimuteoff`: Disables native HDMI/DP Volume & Mute controls and falls back to fixed-volume passthrough output.
   - `-iclhdmidbg`: Enables verbose debug logging via `lilu_os_log`.
   - `-iclhdmibeta`: Enables loading on beta/newer kernel versions if gated by `Lilu::shouldLoad`.

### Post-Boot Verification

```bash
# Verify loaded kexts
kextstat | grep -E "Lilu|AppleALC|SimpleHDA|IceLakeHDMI"

# Inspect IceLakeHDMIAudio telemetry in IORegistry
ioreg -lw0 | grep IceLakeHDMI

# Check CoreAudio output devices
system_profiler SPAudioDataType
./build/ca-devices

# Inspect live HDA codec verbs (0x8086280f)
./build/iclverb dump
./build/iclverb eld 10
```
