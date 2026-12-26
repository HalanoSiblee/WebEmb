# WebEmb
Embedded web app technology for linux desktop

## diagram
Here what the bundler exactly does before compilation

```
┌──────────ELF──────────┐
│10101010101010101010101│                                   ┌───WEBKIT────┐
│10101010101010101010101│ ─────────▶ WebEmb Runtime ◀──▶ │0101010101010│
│10101010101010101010101│                                   │0101010101010│
┌─────────ROMFS─────────┐                                   │0101010101010│
│10110110110110110110110│                                   │0101010101010│
│10110110110110110110110│                                   │0101010101010│
│10110110110110110110110│                                   │0101010101010│
│10110110110110110110110│                                   │0101010101010│
│10110110110110110110110│ ─────────▶ ./index.html          │0101010101010│
│10110110110110110110110│            ./js/framework.js      └─────────────┘
│10110110110110110110110│            ./assets/image.webp
│10110110110110110110110│
┌─────────META──────────┐
│METADATAMETADATAMETADAT│ ─────────▶ SVG DATA
└───────────────────────┘            Author
                                     Company
                                     Version
                                     URL
```

This early adoption of the project it produce tiny binray with embedded web directory into romfs \
Later version the project will swap from ~~webkitgtk-6.0~~ to wpewebkit 

## Build

you need

~~- webkitgtk-6.0~~
~~- gtk4~~
- webkit2gtk-4.1
- pkgconf
- clang or gcc
- c++20
```
cd src
make -j$(nproc)
./webemb-bundler
```
----

|-|-|
|----|----|
|![img1](./media/two.png)|![img2](./media/three.png)|

----

@HalanoSiblee Code Operation - AI assistance used.
