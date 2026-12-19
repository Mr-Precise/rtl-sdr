rtl-sdr turns your Realtek RTL2832 based DVB dongle into a SDR receiver
======================================================================
Discord support server:  
[![Discord](https://img.shields.io/discord/903499832721833994?style=for-the-badge&logo=discord&logoColor=white&color=5865F2&label=Discord)](https://discord.gg/HP99wM4yNR)  
[![Downloads](https://img.shields.io/github/downloads/Mr-Precise/rtl-sdr/total?style=for-the-badge&logo=github&logoColor=white&color=477CE0&label=Downloads)](https://github.com/Mr-Precise/rtl-sdr/releases)

Experimental R820T/R820T2/R860 rtl-sdr tuner driver that tunes down to ~2 MHz without hardware modifications.

Realtek RTL2832U based hardware can be used as a cheap SDR (Software-defined radio).  
This device allows transferring raw I/Q samples to your PC/laptop/etc via USB.

History:  
2017-2018: Backporting features and bug fixes from upstream and newer forks.  
2021: Fully migrated to the CMake build system.  
2022-2023: More fixes, add's, and improvements.  
2023-2026: Driver optimizations, direct sampling improvements, expanded tuner/hardware support, and Modern CMake integration.  
2026: Fixed-IF LO stabilization, adaptive no-hwmod HF/MF filtering & calibrated gain staging down to ~2 MHz, I2C caching & batch writes, hardware RSSI & overflow/drop counter APIs, transparent direct usbfs kernel bridge for Wine (32/64-bit), thread-safe runtime control locking, and other improvements.

## Dependencies
### Linux
Debian/Ubuntu:
```
sudo apt install build-essential pkg-config cmake git libusb-1.0-0-dev
```
Arch/Manjaro:  
Note: package has added to the [AUR](https://aur.archlinux.org/packages/rtl-sdr-exp-git), or you can use PKGBUILD.  
```
pacman -S cmake libusb
```
### Windows
[Visual Studio](https://visualstudio.microsoft.com/) or MinGW/[msys](https://www.msys2.org/)/[LLVM Clang MinGW](https://github.com/mstorsjo/llvm-mingw) etc...  
libusb [libusb/releases](https://github.com/libusb/libusb/releases)  
[pthread-win32 library](https://github.com/GerHobbelt/pthread-win32)  
Latest [CMake](https://cmake.org/download/) or [Old CMake](https://github.com/Kitware/CMake/releases/tag/v3.13.4) for 2003/XP  
Recommended for use: [Precompiled static libs (build kit)](https://github.com/Mr-Precise/SDR-binary-builds-stuff/releases/tag/windows)

### macOS
```
brew install libusb pkg-config cmake
```
## Clone repo

```
git clone https://github.com/Mr-Precise/rtl-sdr/

cd rtl-sdr
```

## Build: linux/macOS
### Configure:
run cmake and start compilation. cmake will accept some options, e.g.
* `-DINSTALL_UDEV_RULES=ON`, default is `OFF`
* `-DDETACH_KERNEL_DRIVER=ON`, default is `OFF`
* `-DENABLE_ZEROCOPY=ON`, default is `OFF`
* `-DLINK_RTL_APPS_WITH_STATIC_LIB=ON`, default is `OFF`
* `-DINSTALL_STATIC_LIB=ON`, default is `ON`

all cmake options are optional  
* `-DCMAKE_INSTALL_PREFIX=/usr` default install prefix on ubuntu.

```
mkdir build && cd build
cmake .. -DINSTALL_UDEV_RULES=ON -DDETACH_KERNEL_DRIVER=ON
```
### Build:
using make utility:
```
make -j$(($(nproc) + 1))
```
or build using cmake:
```
cmake --build . --config Release
```

## Install
setup into prefix, usually will require `sudo`:
```
sudo make install
sudo ldconfig
```
or build & install using cmake:
```
cmake --build . --config Release --target install
```
or if you manually build the package from the directory:
```
make install DESTDIR=build_folder_name
```
# Download Release binary builds
[Latest releases](https://github.com/Mr-Precise/rtl-sdr/releases/latest) builds - for Linux (amd64, i386, armhf, arm64), macOS intel, Windows: (x86 32/64 + ARM64 MSVC and MinGW cross-builds), Android.

# Download Development binary builds

[GitHub Actions](https://github.com/Mr-Precise/rtl-sdr/actions) builds - for Linux amd64 and macOS.  
[Nightly releases](https://github.com/Mr-Precise/rtl-sdr/releases/tag/nightly) builds - for Linux, macOS, Windows: MSVC and MinGW cross-builds.

# Supported Software List
- [Gqrx](https://github.com/gqrx-sdr/gqrx)
- [SDR++](https://github.com/AlexandreRouma/SDRPlusPlus)
- [SDRangel](https://github.com/f4exb/sdrangel)
- [SatDump](https://github.com/SatDump/SatDump)
- [GNU Radio](https://github.com/gnuradio/gnuradio)
- [OpenWebRX](https://github.com/jketterl/openwebrx) / [OpenWebRX+](https://github.com/luarvique/openwebrx)
- [rtl_433](https://github.com/merbanan/rtl_433)
- [SDRSharp](https://airspy.com/download/)
- [CubicSDR](https://github.com/cjcliffe/CubicSDR)
- [HDSDR](https://hdsdr.de/) and other [Winrad](https://www.i2phd.org/winrad/) compatible programs using [ExtIO_RTL](https://github.com/Mr-Precise/ExtIO_RTL)
- [etc](https://www.rtl-sdr.com/big-list-rtl-sdr-supported-software/)  

## Transparent Wine Support (Linux)

Running Windows SDR software (SDR#, HDSDR with [ExtIO_RTL](https://github.com/Mr-Precise/ExtIO_RTL), SharpSDR, etc.) under Wine has historically failed because Wine does not implement raw WinUSB access.

This library includes a direct usbfs bridge (`rtl_wine_usbfs`):
- **Drop-in replacement:** Replace `rtlsdr.dll` (or `librtlsdr.dll`) in the application folder and it will use the dongle directly under Wine (requires normal Linux USB permissions via `rtl-sdr.rules` and no `dvb_usb_rtl28xxu` lock).
- **Direct kernel access:** Both 32-bit and 64-bit Windows builds detect Wine at runtime and talk directly to `/dev/bus/usb` without extra Windows drivers.
- **No TCP Franken-bridge:** Works without `rtl_tcp` tunnels on localhost, USB-over-IP, or patched Wine builds.

## Setup for SDR only use - without DVB compatibility:

- a special USB vendor/product id got reserved at http://pid.codes/ : 0x1209/0x2832
- for such devices the linux kernel's DVB modules are not loaded automatically,
  thus can be used without blacklisting dvb_usb_rtl28xxu below /etc/modprobe.d/
- this allows to use a second RTL dongle for use with DVB in parallel
- the IDs can be programmed with 'rtl_eeprom -n' or 'rtl_eeprom -g realtek_sdr'  

## Restoring broken devices (Corrupted / Blank EEPROM):

If your dongle is broken or unrecognized due to corrupted EEPROM data or a bad VID:PID (e.g. `0000:0000`, `ffff:ffff`, `0bda:2831`), you can restore it via `rtl_eeprom -B` without opening the case or shorting pins:

```bash
# Detect dongles with broken or corrupted IDs:
rtl_eeprom -B

# Restore default Realtek configuration:
rtl_eeprom -B -g realtek

# Or recover a specific bad VID:PID:
rtl_eeprom -B 1234:5678 -g realtek
```

On Windows, if the device has an invalid VID/PID (such as `0000:0000`), it appears as an "Unknown USB Device". Open [Zadig](https://zadig.akeo.ie/) ("Options -> List All Devices") and install the WinUSB driver for it before running `rtl_eeprom -B`.

## Dev documentation:
### Connect && use library on your project:

#### 1. If using find_package (recommended):
```cmake
find_package(rtlsdr REQUIRED)

target_link_libraries(${PROJECT_NAME} PRIVATE
    rtlsdr::rtlsdr         # Recommended: automatically selects shared or static
    # rtlsdr::rtlsdr_shared # Or link shared explicitly
    # rtlsdr::rtlsdr_static # Or link static explicitly
)
```

*Classic/legacy CMake variables are also supported:*
```cmake
find_package(rtlsdr REQUIRED)
include_directories(${RTLSDR_INCLUDE_DIRS})
target_link_libraries(${PROJECT_NAME} PRIVATE ${RTLSDR_LIBRARIES})
```

#### 2. If used as a git submodule:
```cmake
add_subdirectory(rtl-sdr)

# Target names and include directories are fully identical to find_package:
target_link_libraries(${PROJECT_NAME} PRIVATE
    rtlsdr::rtlsdr         # (or rtlsdr::rtlsdr_static / rtlsdr::rtlsdr_shared)
)
```

#### 3. If using pkg-config (pkg_check_modules):
```cmake
find_package(PkgConfig REQUIRED)
pkg_check_modules(RTLSDR REQUIRED librtlsdr)

target_include_directories(${PROJECT_NAME} PRIVATE ${RTLSDR_INCLUDE_DIRS})
target_link_libraries(${PROJECT_NAME} PRIVATE ${RTLSDR_LIBRARIES})
```

## (old) Notes on the mutability tree (2014/09/29)
Based on developments by Oliver Jowett from [mutability repo](https://github.com/mutability/rtl-sdr)  
### See old [README.old.md](README.old.md) for details
