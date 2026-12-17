# IceLakeHDMIAudio

`IceLakeHDMIAudio.kext` enables **HDMI, DisplayPort, and USB-C audio** (sound output to external monitors and TVs) on **10th-Gen Intel Ice Lake** computers running **macOS 26 Tahoe**, while keeping your built-in speakers working normally.

## Features

- Works with HDMI ports, DisplayPort monitors, and USB-C display hubs/adapters.
- Supports the macOS volume slider and keyboard volume/mute keys (`F10`, `F11`, `F12`, Control Center, and Sound Settings).
- Automatically restores external display audio after **Sleep / Wake**.

## Requirements

- A **10th-Gen Intel Ice Lake** computer with Intel integrated graphics.
- **macOS 26 Tahoe** booted with **OpenCore**.
- `Lilu.kext`, `AppleALC.kext`, and `SimpleHDA.kext` already installed in your EFI.

## Installation (No Coding Required)

Use **OpenCore Auxiliary Tools (OCAT)** or **ProperTree** to edit your OpenCore config:

1. **Download the latest release**:
   Go to [**Releases**](https://github.com/devduong/IceLakeHDMIAudio/releases), download `IceLakeHDMIAudio-1.0.8-RELEASE.zip`, and double-click to unzip `IceLakeHDMIAudio.kext`.

2. **Copy to your EFI**:
   Mount your EFI partition and copy `IceLakeHDMIAudio.kext` into `EFI/OC/Kexts/`.

3. **Update `EFI/OC/config.plist`**:
   - **In `Kernel → Add`**: Add `IceLakeHDMIAudio.kext`, make sure it is **Enabled**, and order your kexts like this:
     `Lilu.kext` → `AppleALC.kext` → **`IceLakeHDMIAudio.kext`** → `SimpleHDA.kext`
   - **In `DeviceProperties → Add`**: Look inside `PciRoot(0x0)/Pci(0x1F,0x3)` and `PciRoot(0x0)/Pci(0x2,0x0)`. If either section has a row named **`No-hda-gfx`**, delete that `No-hda-gfx` row (keep all other rows unchanged).

4. **Save & Restart**:
   Save `config.plist`, restart your Mac, connect your monitor or TV, and select it in **System Settings → Sound → Output**.

## Tips & Troubleshooting

- **Monitor appears in Sound Output, but no sound comes out?**
  Many desktop monitors do not have built-in speakers. Plug headphones or external speakers into the **3.5mm Audio Out** port on the back of your monitor.
- **Prefer fixed 100% volume controlled only from your TV/monitor?**
  Add `-iclhdmivoloff` to `boot-args` in `config.plist`.
- **Need to turn off this kext temporarily at startup?**
  Add `-iclhdmioff` to `boot-args` in `config.plist`.
