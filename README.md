# MouseVolume

Ultra-lightweight native Windows utility (C++20 / Win32 / WASAPI) that lets you adjust the current default Windows audio device volume in **1% increments** by holding **Mouse 1 (Left Click)** and scrolling the **mouse wheel**.

## Features

- **Mouse 1 + Scroll Wheel = ±1% Volume**: Hold the left mouse button and scroll up or down — each wheel notch adjusts Windows' current default audio output device by 1% (scroll events are consumed while adjusting so background windows don't scroll).
- **Zero-Lag Threaded Architecture**: Dedicated WASAPI background worker thread with automatic burst coalescing — rapid scrolling updates both the OSD (< 1 ms) and system volume immediately without input lag.
- **Automatic Default Device Tracking**: Follows Windows default audio output device changes (e.g. headphones ↔ speakers) automatically via `IMMNotificationClient` and stays synced with external volume changes via `IAudioEndpointVolumeCallback`.
- **Clean On-Screen Display (OSD)**: Translucent, click-through, non-activating (`WS_EX_NOACTIVATE`) volume pill on the primary monitor with smooth fade-out. Never steals focus from games or apps.
- **System Tray Icon**: Sits quietly next to the clock with a right-click menu to exit cleanly (`Lopeta`). Automatically restores if `explorer.exe` restarts.
- **Tiny & Leak-Free**: ~195 KB standalone `.exe`, ~2 MB private RAM, 0% idle CPU, zero external DLLs or runtime dependencies, and deterministic RAII resource cleanup.

## Download & Usage

1. Download **`MouseVolume.exe`** from the [Latest Release](https://github.com/jorksx/MouseVolume/releases/latest).
2. Double-click `MouseVolume.exe` — a speaker icon appears in the Windows system tray.
3. Hold **Left Mouse Button** and scroll the **mouse wheel** to adjust volume by 1% per notch.
4. Click the tray icon → **Lopeta** to exit.

### Notes
- **Windows SmartScreen**: Because the binary is not digitally code-signed, Windows may show a SmartScreen warning on first launch (*More info → Run anyway*).
- **Elevated (Administrator) Apps/Games**: Windows UIPI blocks non-elevated mouse hooks over elevated windows. If you want volume scrolling to work over a game or app running as Administrator, run `MouseVolume.exe` as Administrator as well.

## Building from Source

Requires **MinGW-w64 (UCRT)** (`g++` and `windres`) on `PATH`:

```bat
build.bat
```

This produces a standalone, statically linked `MouseVolume.exe` using only built-in Windows system DLLs.

## License

MIT — see [LICENSE](LICENSE).
