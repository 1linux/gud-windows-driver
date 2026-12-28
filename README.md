# GUD USB Display driver for Windows

Use [GUD (Generic USB Display)](https://github.com/notro/gud) devices as monitors on Windows. Linux has a driver for them in
the kernel, this is the counterpart for Windows 10 and 11.

Plug the display in and it appears as a normal monitor in the Windows display settings. Android phones and tablets can be
displays too, see [below](#android-phones-and-tablets).

Tested on Windows 11 with

- a [Thumby running thumby-usb-display](https://github.com/1linux/thumby-usb-display) (72x40, 1 bit), but not again since
  phone support was added,
- a Datalogic Memor 20 (Android 9) running [gud-android](https://github.com/1linux/gud-android).

Other GUD devices, such as a Raspberry Pi with the GUD image, should work but have not been tested yet. Reports are welcome.

## Install

There is no release yet. Until then take the ZIP file from the newest successful run under [Actions](../../actions)
(artifact `GudUsbDisplay-x64`, needs a GitHub account) or [build it yourself](#build).

1. **Extract** the ZIP file. The artifact contains another ZIP file, extract that too.
2. Double-click `install.cmd` and confirm the administrator prompt.
3. Plug in the display.

This also installs `GudPhone.exe`, a small program next to the clock that starts with Windows. It is only needed for phones.

`uninstall.cmd` removes the driver, `GudPhone.exe`, the log and the certificate again.

Requirements: x64 PC, Windows 10 version 1903 or later. Test mode is not needed.

### About the certificate

The driver is not signed by Microsoft. Windows only installs drivers with a trusted signature, so `install.ps1`

1. creates a certificate that exists only on your PC,
2. adds it to *Trusted Root Certification Authorities* and *Trusted Publishers* of the PC,
3. signs the driver with it and deletes the private key.

No certificate is shared between PCs, and nothing else can be signed with yours afterwards. The certificate is called
*GUD USB Display (self-signed on this PC)*.

**Smart App Control** (Windows 11) will probably block the driver. The installer stops if it is on. On PCs managed by a
company, policies may forbid self-signed drivers.

## What it does

- Reads resolution, pixel format, EDID and connector state from the device, nothing is specific to one model.
- Runs one instance per device.
- Sends only changed areas, LZ4 compressed if the device supports it.
- Follows the connector state: three queries right after plugging in like Linux, two more after 2.5 and 5.5 seconds, then
  one every 10 seconds, if the device asks for polling. The two extra queries are for devices that report "disconnected"
  at first, such as the Thumby since firmware 0.5.
- **Small displays:** Windows does not accept very small monitors. For displays below 640x480 the driver offers integer
  multiples and scales them down. A 72x40 display is offered as 288x160 up to 1728x960, 864x480 by default. The larger the
  desktop, the smaller its content. Set the desired mode in the display settings.

### Limits

- One monitor per device.
- No interlaced modes, no rotation property of GUD devices, no backlight control. Turning a phone works, it offers a new mode.
- No ARM64 package.

## Supported devices

Vendor specific interfaces (class FF) with these USB vendor ids, the same as in the Linux driver:

| Vendor id | Product id in the Linux driver |
|---|---|
| 1d50 | 614d |
| 16d0 | 10a9 |
| 1209 | 4fb3 |
| 18d1 | 2d00, 2d01 (Android phones and tablets, see below) |

These vendor ids are shared by many projects. Whether a device is a GUD display is decided by its GUD descriptor. Another
device with one of these ids and no driver of its own shows error code 10 instead of 28 once this driver is installed.

### Android phones and tablets

Work in progress, so far only tested with one device. A phone or tablet with the app from
[gud-android](https://github.com/1linux/gud-android) becomes a monitor over USB:

1. Install the app on the phone.
2. Plug in the phone. `GudPhone.exe` asks once per phone whether it should be a display. Change it later with the icon next
   to the clock.
3. If Android asks whether to open the app, allow it. The picture appears after about six seconds. If the app keeps waiting
   for the PC after the first setup, unplug the cable and plug it in again.

`GudPhone.exe` switches the phone to accessory mode and lets the desktop follow when the phone is turned. Phones that were
not chosen stay as they are. Touch does not work yet.

Without USB debugging Windows uses the phone for files and lets no other program reach it. For a chosen phone GudPhone
therefore replaces that driver with WinUSB, only for this phone and after an administrator prompt. Windows then no longer
shows its files until the phone is unchecked in the menu, which also ends the display at once. If the USB settings of the
phone are changed, the question can come again. With USB debugging no driver is replaced, but `adb` can get in the way, as
only one program can use a phone.

GUD runs through a tunnel, because Android gives apps no access to USB control requests. The driver installs for every
phone in accessory mode. It greets the app until one listens, and sends nothing more if that is not a GUD app.

## Troubleshooting

- The log is in `C:\ProgramData\GudUsbDisplay\driver.log`.
- No picture: check in *Settings > System > Display* that the monitor is set to *Extend*.
- A major Windows upgrade can remove the driver (error code 28 in the Device Manager). Run `install.cmd` again.

## Build

Visual Studio 2022 with the C++ workload and the Windows Driver Kit 10.0.26100 are required.

```powershell
src\GudTest\build_test.cmd                                   # tests with a simulated device, no WDK needed
powershell -ExecutionPolicy Bypass -File build.ps1           # creates out\GudUsbDisplay-<version>-x64.zip
```

| Path | Content |
|---|---|
| `src/GudUsbDisplay/Driver.*` | WDF and IddCx part: PnP, USB transport, monitor, swap chain |
| `src/GudUsbDisplay/GudCore.*` | GUD protocol, pixel formats, scaling, LZ4, EDID, modes |
| `src/GudUsbDisplay/TunnelTransport.*` | GUD through the tunnel of the Android app |
| `src/GudUsbDisplay/tunnel.*`, `gud_tunnel.h` | Tunnel messages, unchanged copies from gud-android |
| `src/GudPhone` | Notification area program for phones |
| `src/GudTest` | Tests for GudCore and the tunnel |
| `installer` | Scripts that are shipped with the driver |

GitHub Actions builds every push. Pushing a tag such as `v1.0.0` creates a draft release with the ZIP file.

## License

[Microsoft Public License (MS-PL)](LICENSE), because the driver is based on Microsoft's Indirect Display Driver Sample. See
[THIRD-PARTY.md](THIRD-PARTY.md).
