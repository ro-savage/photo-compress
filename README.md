# Image Compressor

Right-click photos in Finder → **Compress**. They're compressed in place, and a small message pops up for a moment saying how much space was saved. No window, no Dock icon. The app launches, does the work, and quits.

Free and open source under the [MIT License](LICENSE). [Website](https://compressor.ro-tools.com/) · [Report a bug](https://github.com/ro-savage/photo-compress/issues)

## Download for Mac

[Download Image Compressor 1.1](docs/Image-Compressor.dmg) for Apple silicon and macOS 26 or later. Open the DMG, drag Image Compressor onto Applications, eject the disk image and open the app from Applications once. This build is ad hoc signed and not notarized. If blocked, use System Settings → Privacy & Security → Open Anyway only if you trust the download.

**Test with copies first.** Compression is lossy. Files are replaced in place without a backup.

## Use

Select one or more images (or a folder) in Finder, then right-click and choose either:

- **Quick Actions → Compress** (on some macOS versions it's under **Services**)
- **Open With → Image Compressor**

## What it does

- **JPEG**: re-encoded with [mozjpeg](https://github.com/mozilla/mozjpeg) at quality 70. A typical 12 MP iPhone photo goes from ~5.5 MB to ~1.8 MB.
- **HEIC**: re-saved with Apple's encoder at 0.6 quality.
- **PNG**: reduced to a palette of up to 256 colours (as few as still look right), and hidden colour data under transparent areas is removed. Transparency is kept. If 256 colours would look bad, it stays full-colour. 16-bit and interlaced PNGs only get a lossless re-save. Embedded XMP and Content Credentials (C2PA) are dropped.
- **Originals are replaced.** A file is only replaced if it shrinks by at least 5%. Anything already small, animated, or not an image is left alone.
- Keeps EXIF (date taken, camera, GPS), rotation, colour profile, Finder tags and the file's created/modified dates. HEIC files also keep Portrait depth data.
- **Drops the HDR layer** (gain map) to save space, so photos look standard rather than extra-bright on HDR screens.
- Damaged or incomplete JPEGs and PNGs are refused, never replaced.

## Install / rebuild

Needs an Apple silicon Mac on macOS 26 or later with Apple's command line tools (`xcode-select --install`).

```sh
git clone https://github.com/ro-savage/photo-compress.git
cd photo-compress
./install.sh
```

This builds `Image Compressor.app` with `swiftc` and `clang` (no Xcode project needed). mozjpeg is linked statically from `vendor/mozjpeg`, and PNG support uses only the zlib built into macOS, so the app has no Homebrew dependency. The app is installed into `/Applications`. Settings (`jpegQuality`, `heicQuality`, `minSavingsFraction`) are at the top of `Sources/main.swift`; PNG quality settings are at the top of `Sources/png_recompress.c`.

A log of every file and what happened to it is written to `~/Library/Logs/Image Compressor.log`.

If **Compress** doesn't appear in the right-click menu, run `killall Finder`, or turn it on in
System Settings → Keyboard → Keyboard Shortcuts → Services → Files and Folders.

## Packaging

Run `./package.sh` with Python 3.12+ and Apple command line tools on an Apple silicon Mac. Packaging installs dmgbuild and Pillow in a local virtual environment under build/. This builds without installing, verifies the ad hoc signature and creates `dist/Image-Compressor.dmg`. It also updates the website download in `docs/` and packages the site. Update the version in the website and Info.plist before building a new version.

## Static website

Upload `dist/compressor-site.zip` to Cloudflare Pages and set the custom domain to `compressor.ro-tools.com`. The archive contains the contents of `docs/` with index.html at the root and the Mac download alongside it. No build command or server code is needed. Run `./package-site.sh` after website-only changes to refresh the upload without rebuilding the app.

## License

[MIT](LICENSE). The bundled mozjpeg library in `vendor/mozjpeg` keeps its own licenses.

This software is based in part on the work of the Independent JPEG Group. See [mozjpeg notices](vendor/mozjpeg/LICENSE.md).
