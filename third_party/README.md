# Vendored single-file libraries

These headers are vendored so the launcher and scan tools build without a
network fetch or a system package manager.

| File | Source | License |
|---|---|---|
| `stb/stb_image.h` | https://github.com/nothings/stb | public domain / MIT (see the end of the header) |
| `stb/stb_image_write.h` | https://github.com/nothings/stb | public domain / MIT (see the end of the header) |
| `stb/stb_truetype.h` | https://github.com/nothings/stb | public domain / MIT (see the end of the header) |
| `nlohmann/json.hpp` | https://github.com/nlohmann/json (v3.11.3) | MIT (see the header) |

The UI fonts live in `assets/fonts`: PT Sans Regular/Bold and Sawarabi Gothic
Regular (fallback for Japanese glyphs), all under the SIL Open Font License;
the license texts are `assets/fonts/OFL-PTSans.txt` and
`assets/fonts/OFL-SawarabiGothic.txt`.
