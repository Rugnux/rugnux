# rugnux logo

The night sky over Piz Rugnux drawn as a diffraction image: the moon is the direct beam with its halo ring, the
stars sit on a reciprocal lattice, the faint lines are detector module gaps. Below it the snowy mountain, the
hillside viaduct of the Albula line with a red train running into the spiral tunnel, and in front Albula
viaduct I with the winter pass road (the sledge run) through its central arch and the river Albula, in its bed
a few metres below the road, through the arch to the right. The frame is square on top and closed at the
bottom by the dark bowl of the valley.

## Files

| file | use |
|---|---|
| `rugnux-logo.svg` | the full emblem, 512 x 512 |
| `rugnux-icon.svg` | the emblem simplified for 16 to 64 px (favicon, app icon): no gap lines, eight large stars, heavier halo, larger moon and train, four arches instead of five on the upper viaduct, no runner tracks or ripples |
| `rugnux-github.svg`, `rugnux-github.png` | the icon as a full square with no clip, for a GitHub repository or organisation avatar (GitHub rounds the corners itself); the PNG is 1024 x 1024. In a circular crop (user avatar) the halo is cut slightly |
| `rugnux-banner.png` | emblem, word and the title of the paper on night blue, 1280 x 400, for the README; not from `gen.py`, the title is set in Nunito (SIL Open Font License) |
| `rugnux-mono.svg` | one-colour mark, `currentColor` only (the root sets `color="#0c1445"`; set `color` to white for dark backgrounds). No background is filled: the things are ink, the rest is open |
| `rugnux-wordmark.svg` | the word "rugnux" in its own monoline letters (stroke 22, round caps and joins, x-height 80) |
| `rugnux-lockup.svg` | emblem + word for light backgrounds (transparent) |
| `rugnux-lockup-dark.svg` | emblem + word on `#0f1324`, word in `#f4f2ff` |
| `gen.py` | the generator of all of the above: `python3 gen.py [OUTDIR] [--no-render]`, Python standard library only; on macOS it also renders PNG previews into `preview/`, which is not kept here |

All SVG files are flat: paths, circles, rectangles and clip paths only; no gradients, filters, fonts or
embedded images. Qt does not draw clip paths, so a Qt program needs a PNG. Edit `gen.py` (parameter sets `BASE`, `ICON`, `MONO`) rather than the SVG files.

In the lockups the word is the viaduct continued: it is scaled by 103.53/80 so that its letter "n" is exactly one
bay of the foreground viaduct (stroke = pier, inner arch = opening) and set at the height where the arches
coincide. Its x-height then tops out on the viaduct's deck and the letters stand on the emblem's base line.

## Palette

| colour | hex | used for |
|---|---|---|
| night | `#0c1445` | sky, valley bowl, wordmark, one-colour mark |
| gap | `#1a2470` | detector module gap lines |
| halo | `#6343ff` | halo ring (at 60 % opacity) |
| moon | `#cdd3e3` | moon |
| white | `#ffffff` | stars |
| snow | `#f4f2ff` | lit snow, valley floor, wordmark on dark |
| shade | `#9d8ff5` | snow in shade, rock rib, water |
| glint | `#d8d1ff` | packed snow of the road, banks of the stream |
| forest | `#1b1878` | forest flank, firs |
| deep | `#141158` | forest seen through the arches |
| black | `#05071c` | tunnel mouth, underframe of the train |
| stone | `#efe3c8` | viaducts, portal |
| red | `#e0242f` | train |
| gold | `#ffd866` | train windows |
| page (dark) | `#0f1324` | background of the dark lockup |

## Credits and licence note

The drawing is original artwork, drawn from scratch as geometry in `gen.py`; no photograph was traced. The
understanding of the terrain (where the line, the road and the river run, the levels, the shape of the
mountain) came from swisstopo maps and elevation data (source: Federal Office of Topography swisstopo) and
from freely licensed Wikimedia Commons photographs, used as visual reference only. No Rhaetian Railway logo,
lettering or livery details are reproduced. The PSI logo is not used.
