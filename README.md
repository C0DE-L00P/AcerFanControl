# Acer Fan Control

A small Windows app, written in C, that switches an Acer laptop fan between **maximum** and **automatic**, by hand or by a temperature rule.

> **Use at your own risk.** The app sends commands directly to the laptop's embedded controller. It was written for an Acer Aspire A315. Other models, including other A315 variants, may behave differently.

## Features

- Max fan now, or reset to automatic control
- Temperature rule with a start point, a lower limit and a minimum run time
- Dark interface
- Keeps running in the system tray
- Optional start with Windows
- Returns the fan to automatic on exit

In-between fan speeds are not supported.

## Requirements

- Windows 10 (64-bit)
- Administrator rights
- The `LPCFilter` driver. The [original project](https://github.com/kubik-jaroslav/AcerFanControl) provides it in `drivers.zip` (run `common.exe`). The installer is labelled Toshiba, so create a restore point first.

## Usage

1. Copy `fangui.exe` to `C:\Program Files\FanControl\` and run it.
2. Set the temperatures and click **Start rule**.
3. Turn on **Start with Windows** if you want it.

The program folder matters because the startup task runs with Administrator rights. Turn the startup option off before moving or deleting the app.

The temperature comes from the Windows thermal zone reading. On some laptops it is missing or does not change, so check that it rises under load before relying on the rule.

### Command line

`fanctl.c` is a minimal version without a window:

```
fanctl check | on | off
```

## Build

With MinGW-w64, with `fangui.c`, `fangui.rc` and `admin.manifest` in one folder:

```
x86_64-w64-mingw32-windres fangui.rc -O coff -o fangui.res
x86_64-w64-mingw32-gcc -O2 -s -static -municode -mwindows -D_WIN32_WINNT=0x0601 -o fangui.exe fangui.c fangui.res -lpdh -ldwmapi -lshell32 -lgdi32
x86_64-w64-mingw32-gcc -O2 -s -static -D_WIN32_WINNT=0x0600 -o fanctl.exe fanctl.c
```

## Troubleshooting

| Problem | What to try |
|---|---|
| Cannot open the LPCFilter driver (error 2) | Reinstall the driver and restart. A Windows update can remove it. |
| Temperature shows `--` | Windows is not reporting it. Use **Max now** instead. |

## Credits

The fan commands come from [AcerFanControl](https://github.com/kubik-jaroslav/AcerFanControl) by Jaroslav Kubik, which builds on [acer_5750G_fan_maximiser](https://github.com/neduard/acer_5750G_fan_maximiser).
