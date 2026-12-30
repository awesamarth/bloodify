# Bloodify on Linux

The same app for Linux on x86-64, under Wayland or X11. What was macOS has a Linux part in the `linux/` folders; everything else is shared, and the Mac's code is as it was.

    app/bloodify/linux/build.sh     # makes out/bloodify-linux-x86_64.tar.gz, with an install.sh for ~/.local

| macOS | Linux |
| --- | --- |
| Core Audio | PipeWire or PulseAudio (`sound/linux/speaker.c`) |
| Core Audio's file decoders | the `ffmpeg` program (`sound/linux/files.c`) |
| Metal | Vulkan through wgpu (`visuals/metal/linux/stage.c`) |
| URLSession | libcurl (`librespot/linux/linux.c`) |
| Keychain | libsecret, or a file only its owner reads when there is no keyring |
| Now Playing, media keys | MPRIS (`app/bloodify/linux/bloodify.c`) |
| SF Symbols | Phosphor icons (`app/bloodify/linux/icons.blood`) |

Its fonts are in `app/bloodify/linux/fonts`: Geist with the letters of other scripts from Noto, as the toolkit takes a text's letters from one font on Linux. The scripts beside them make them anew.

Not there yet: visuals and the equalizer while Soloist plays, pausing when headphones are unplugged, remembering the window's place.

Files: `~/.config/bloodify` and `~/.cache/bloodify`. ⌘ is Ctrl.

Without a graphics card visuals are refused as too slow; `BLOODIFY_SLOW_GPU=200` draws them all the same, for tests.
