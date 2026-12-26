# bc7enc in ZA Recomp

Richard Geldreich, Jr.'s BC1-BC5 (`rgbcx`) and BC7 (`bc7enc`) texture block encoders, from
https://github.com/richgel999/bc7enc_rdo (commit b9438627eef73a1157e84201b6fa6eb2ffd6d9f0), unchanged: `bc7enc.cpp`,
`bc7enc.h`, `rgbcx.cpp`, `rgbcx.h`, `rgbcx_table4.h`. **MIT License** (or public domain, at your choice: `LICENSE`).
The rest of that repository (the ISPC encoder, the rate-distortion optimizer, LodePNG) is not used and not here.

They are used only by **hd_encode** (`tools/za/hd_encode.cpp`), the small program that packs the HD texture pack's
textures on Linux, where Microsoft's texconv doesn't exist (`tools/za/hd_pack.py`, `encoder()`). It is shipped in
`zaprompts/` of the Linux release and not in the Windows one.
