# Third-party notices

remmacc uses no third-party libraries: it links only against Windows system libraries (CNG, Direct3D 11, Winsock, User32/GDI32/ComCtl32).

## Ported code

### Apple adaptive codec decoder (`src/mvs.c`)

`src/mvs.c` is a C port of `src/Vesper.Core/Rfb/Decoders/MvsDecoder.cs` from the **Vesper** project (https://github.com/Totaie/Vesper), distributed under the **MIT License**. Vesper states that its decoder is in turn ported from **ard-rs** (`crates/ard-core/src/mvs.rs`, https://github.com/weidix/ard-rs), licensed **MIT OR Apache-2.0**, and that its structure follows the description by the **remotex** project (MIT).

The byte layouts of the Apple RFB 3.889 dialect (record layer, ViewerInfo, display layout, SetDisplay, scaling, push updates) were taken from the documentation and source of the same projects. They are reimplemented in `src/rfb_apple.c` and `src/net.c`.

> TODO before distribution: copy here the exact copyright line and MIT text from Vesper's `LICENSE` file (and ard-rs's, if required). The MIT License requires the original copyright notice to be included in copies or substantial portions of the software.

The IDCT is the integer algorithm `jpeg_idct_islow` from the Independent JPEG Group's libjpeg (`jidctint.c`). The quantisation tables and the AC Huffman table are the standard values used by the Apple codec, the latter being the JPEG Annex K table.
