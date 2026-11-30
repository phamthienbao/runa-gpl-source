# Runa: source of the GPL and LGPL components

Runa is an iOS app that plays RPG Maker and Ren'Py games. It ships some open-source
components under the GNU GPL and LGPL. This repository holds the complete corresponding
source of those components, as built into each App Store release, together with the scripts
used to build them for iOS.

| Folder | Component | Licence |
|---|---|---|
| `components/mkxpz` | mkxp-z, with Runa's patches applied | GPL-2.0-or-later |
| `components/openal` | OpenAL Soft | LGPL-2.0-or-later |
| `components/fluidlite` | FluidLite | LGPL-2.1-or-later |
| `build-scripts/kb_mkxpz` | the Makefile, meson cross file, scripts and Ruby build patches used to build them for iOS (arm64) | |
| `THIRD_PARTY_NOTICES.md` | the notices shipped inside the app, with every licence text | |

Upstream projects: mkxp-z at https://github.com/mkxp-z/mkxp-z, OpenAL Soft at
https://github.com/kcat/openal-soft, FluidLite at https://github.com/divideconcept/FluidLite.
Runa's changes to mkxp-z are applied in place in `components/mkxpz`, so a diff against the
upstream commit shows them.

## Building for iOS

On a Mac with Xcode, meson, ninja, cmake and Python 3:

```
cd build-scripts/kb_mkxpz
mkdir -p downloads/ios-arm64
cp -R ../../components/mkxpz     downloads/ios-arm64/mkxpz
cp -R ../../components/openal    downloads/ios-arm64/openal
cp -R ../../components/fluidlite downloads/ios-arm64/fluidlite
git -C downloads/ios-arm64/mkxpz init -q   # marks the tree as present, so it is not re-cloned
make all                                   # deps, Ruby, then libmkxpz.a
```

`make deps` fetches the permissively licensed dependencies (SDL2, Ruby, libpng, physfs and
so on) from their upstream projects, as listed in `scripts/ios.make`. `make ruby` builds
Ruby with the patches in `patches/`. `make mkxpz` runs `scripts/build-mkxpz.sh`, which
generates the meson cross file, applies the iOS patches (the tree here already has them applied), and builds
`build-ios-arm64/lib/libmkxpz.a`. The app links that library statically.

## Ren'Py runtime

Builds with Ren'Py support link FFmpeg and FriBidi (LGPL-2.1-or-later) from the Ren'Py
project's own iOS prebuilts, unmodified:

- `renpy-8.5.3-renios.zip`, https://www.renpy.org/dl/8.5.3/renpy-8.5.3-renios.zip,
  sha256 `c4fae153e8276ed0faed5e84ea3e0b7c4bf337f0e3208e9130c6a41748a83b2b`

Their source and build inputs are published by the Ren'Py project at
https://github.com/renpy/renpy-build.

## Versions

Each App Store release is one commit, tagged with its version and build number
(for example `v1.5.6+931`). For any other build we have distributed, including TestFlight
builds, the same component source (the GPL and LGPL components listed above, with their
build scripts) is available on request from kbsoft.support@gmail.com for at least three
years after that build. The rest of Runa is not covered by these licences and is not
published here.
