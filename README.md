# kumowall

Video wallpapers for Windows 10 and 11.

It plays a video behind your desktop icons on every monitor, and it's built to use as little of your PC as possible. It's a single small exe with nothing to install.

## Use it

1. Download the zip from [Releases](https://github.com/yingjiahang/kumowall/releases/latest) and unzip it anywhere.
2. Run `kumowall.exe`. The first time, it asks you to choose a video.
3. To use your own video, drag it onto `set-wallpaper.bat`.

The exe isn't code-signed, so Windows may show "Windows protected your PC" the first time. Click **More info**, then **Run anyway**.

Right-click the tray icon to pick a video, pause it, turn on Start with Windows, or see About. Left-click the tray icon to pause or resume.

For the lowest usage, use an .mp4 at 30 fps that's about your screen's resolution.

## Older PCs

kumowall checks your PC and each video you pick. If the video looks heavy for your PC, it shows a notice once. Right-click the tray icon and pick **Performance tips** to see what it found and what you can change. Each suggestion lists its downside:

- **Make a lighter copy.** Re-encodes the video to H.264, which every graphics chip from about 2011 on can decode. It also brings the video down to your screen's size (720p-class if your graphics chip can't decode it) and to 30 fps. This is the biggest saving. The downsides: it takes a while once, re-encoding loses a little detail, and a lower size or frame rate can look softer or less smooth. Your original is kept.
- **Play only when the desktop is in front.** The video stops whenever any app has focus, even a small window. The downside: the wallpaper only moves when you click the desktop or press Win+D.
- **Pause on battery** and **main monitor only**, with the same kind of trade-offs.

What it counts as a lighter PC is 4 or fewer CPU threads or under 8 GB of memory. To try the tips on a fast PC, set the environment variable `KUMOWALL_SIMULATE_OLD_PC=1` before starting kumowall.

## Performance

- The video is decoded on your GPU and shown once across all monitors.
- It pauses when windows cover your whole screen (one maximized window, or several side by side), when you lock your PC, when the display turns off, and on battery (you can turn that last one off). The tray tooltip says why it paused.
- Audio is ignored, and nothing is written to disk while it plays.

On my two-monitor laptop (8-core Ryzen 7) with a 1080p video, it uses about 0.4% CPU while playing, as Task Manager shows it, and close to 0% while paused.

## Build it yourself

You don't have to trust the exe in Releases. All of kumowall is in `src\main.cpp`, one file you can read in full, and you can build it yourself.

You need Visual Studio 2019 or newer (Build Tools is enough) with the C++ workload. Run `build.bat`. The exe and `set-wallpaper.bat` end up in `build\`.

To sign the exe, set `KUMOWALL_SIGN_CERT` to your code-signing certificate's thumbprint before running `build.bat`. Signing needs `signtool`, which comes with the Windows SDK.

You can also set a video from the command line, even while kumowall is running:

```
kumowall.exe "D:\videos\wallpaper.mp4"
```

Settings are stored in `%APPDATA%\kumowall\kumowall.ini`.

## macOS

There's a native macOS version (macOS 13 Ventura or newer, Apple silicon and Intel) in `mac/`. It's one Swift file, `mac/kumowall.swift`.

It works the same way. The video is hardware-decoded once for all displays and drawn under your desktop icons. Its audio track is never loaded. It pauses when windows or a full-screen app cover the desktop, when you lock your Mac, when the display sleeps, during the screen saver, on battery (you can turn that off), in Low Power Mode, and when your Mac is running hot. Nothing is polled: macOS tells kumowall about each of these, so it does no work at all while paused.

To build it, you need the Xcode command line tools (`xcode-select --install`). Run `mac/build.sh`. The app ends up in `mac/build/kumowall.app`. By default it's a universal, ad-hoc-signed build. Set `ARCHS=arm64` to build for Apple silicon only. Set `KUMOWALL_SIGN_ID` to your Developer ID to sign it for notarization.

The menu-bar cloud lets you pick a video, pause it, turn on Open at Login, or see About. To set a video, you can also drop it on the app icon or run `open -a kumowall video.mp4`.

An ad-hoc-signed app downloaded from the internet is blocked the first time you open it. Right-click it, pick **Open**, then click **Open** again. On macOS 15, go to **System Settings > Privacy & Security** and click **Open Anyway**.

## Linux

There's a native Linux version in `linux/`. It's one C file, `linux/kumowall.c`, built on libmpv. It works on Wayland compositors with wlr-layer-shell (KDE Plasma, Sway, Hyprland, river, labwc, Wayfire, COSMIC, niri and others) and on X11. GNOME on Wayland doesn't let apps draw the wallpaper, so it needs a GNOME Shell extension instead.

It works the same way. The video is hardware-decoded (VA-API, VDPAU or NVDEC) once for all monitors and drawn under everything else. Audio is never decoded. It pauses when windows cover the desktop. On Wayland it also pauses when the screen is off or locked, because the compositor stops showing it. It also pauses when you lock the session, while the PC goes to sleep, on battery (you can turn that off) and in the power-saver profile. Nothing is polled: it waits on events from the compositor, the X server and D-Bus.

To run it, download the tarball for your CPU from Releases and unpack it. It needs mpv's library: `libmpv2` on Debian/Ubuntu, `mpv-libs` on Fedora, `mpv` on Arch. The prebuilt binary is built on Ubuntu 24.04, so it needs glibc 2.39 or newer. On older systems, build it yourself.

```
kumowall ~/Videos/clouds.mp4     # set the video (starts kumowall if needed)
kumowall --status                # what it's doing, and why if it's idle
kumowall --pause | --resume | --quit
kumowall --autostart on          # start when you log in
kumowall --help                  # everything else
```

Settings are stored in `~/.config/kumowall/kumowall.conf`. If your graphics driver has trouble with GPU decoding, set `hwdec=no` there.

To build it, install the packages listed at the top of `linux/Makefile` and run `make -C linux`. The binary ends up in `linux/build/kumowall`. `make -C linux install` puts it in `~/.local/bin`. `make -C linux NATIVE=1` tunes it for your exact CPU.

## License

Copyright (C) 2026 Jiahang Ying

kumowall is free software under the [GNU General Public License v3.0](LICENSE). You can use, copy, change and share it. If you share a changed version, you must release your full source code under GPLv3 too.

It also has two extra terms, allowed by section 7 of the GPL and spelled out in [NOTICE](NOTICE). Any copy or changed version must keep the author credit and project link in the About screen. A changed version must also say that it has been changed from the original.
