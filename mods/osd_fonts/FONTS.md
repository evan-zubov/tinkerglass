# Fonts and symbols in osd_fonts

The files in `assets/` are converted from the sources below: the `.dpf` overlay layers by
`gen_dpf.py` (rasterised or rescaled into the goggles' atlas format, rearranged into its code
order, and cut into separate text and symbol layers), the `.ofa` atlases of the goggles' own OSD
text by `gen_ofa.py` (rasterised or rescaled to the cap heights of the four stock OSD faces and
stored as 8-bit coverage). The mod's own code is AGPL-3.0-or-later; the art keeps its licence.

| Files | Source | Licence |
|---|---|---|
| `text-inav.dpf`, `icons-inav.dpf` | INAV's digital OSD set, `resources/osd/digital/default/36x54` in [inav-configurator][inav] | GPL-3.0, `LICENSE-GPL3.txt` |
| `goggles-inav.ofa` | INAV's digital OSD set, `resources/osd/digital/default/24x36` in [inav-configurator][inav] | GPL-3.0, `LICENSE-GPL3.txt` |
| `text-{betaflight,clarity,default,bold,digital,large,vision}.dpf`, `icons-betaflight.dpf` | `resources/osd/1/*.mcm` in [betaflight-configurator][bf] | GPL-3.0, `LICENSE-GPL3.txt` |
| `text-atkinson.dpf`, `goggles-atkinson.ofa` | Atkinson Hyperlegible 1.006, Copyright 2020 Braille Institute of America, Inc. | SIL OFL 1.1, `OFL.txt` |
| `text-tgl.dpf`, `goggles-tgl.ofa` | `tgl.31034-1-normal.ttf` (added by the goggles' owner; licence as its author set) | - |

Neither configurator names an author for its individual fonts; the licence is the repository's.

The preferred form of the GPL art (what to edit, and what the files are built from) is in those
two repositories at the linked commits. `README.md` has the commands that rebuild every file in
`assets/` from them.

Nothing of DJI's art is in these files: `dji` reads it from the running UI on the goggles (the
overlay) or serves nothing (the goggles' text, where what an atlas lacks stays with the stock
engine). A font you upload stays under its own licence.

[inav]: https://github.com/iNavFlight/inav-configurator/tree/95504dcea167685e2f9adb08f5f17d6ff1a7462f/resources/osd
[bf]: https://github.com/betaflight/betaflight-configurator/tree/6217355e08dec272de5c2fae43bae7427ca78377/resources/osd
