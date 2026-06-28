# pi-zero enclosure — minimal Game Boy Color (portrait)

Parametric OpenSCAD model for a 3D-printed, **micro Game Boy Color**-styled
case around the Pi Zero 2 W + PiSugar 3 + Whisplay HAT stack.

> **Status: design skeleton — NOT printable yet.** The face/styling is
> there; still missing the printable front/back split, port cutouts, and
> real button mechanisms. Re-fit when the RMA Whisplay panel and the real
> MCP23017 + tactile switches are measured.

## Why GBC (portrait), not GBA (landscape)

- Our display is near-square — matches the classic Game Boy screen, not
  the GBA's wide 3:2.
- The Whisplay stack is natively portrait (screen at one end of the 65×30
  board → screen at the top of the face, no 90° rotation).
- The GBC's chunky depth makes our battery+header stack read as authentic.

## Size

Priority was **smallest possible body** over exact GBC proportions, so it
hugs the stack:

| | Original GBC | This model |
|---|---|---|
| Width | 78 mm | **35.6 mm** (~46%) |
| Height | 133.5 mm | **70.6 mm** (~53%) |
| Depth | 27.4 mm | **25 mm** (~91%) |

Only ~5.6 mm wider/taller than the bare 65×30 board — about as small as the
stack allows. The near-square panel fills most of the face width.

## Files

| File | What |
|------|------|
| `enclosure.scad` | The GBC body + face (screen bezel, D-pad, A/B, Start/Select, speaker grille) and a cosmetic `product` render. **Open this.** |
| `params.scad` | Board/stack dimensions. `// VERIFY` = confirm before printing. |
| `components.scad` | Dimensional mock-ups of the Pi/PiSugar/Whisplay (fit reference). |
| `renders/` | Preview PNGs (front / iso / side / shell). |

## Render / export

```sh
# preview (views: product | closed | shell)
openscad -D 'view="product"' --viewall --autocenter \
  --imgsize=900,1400 --camera=0,0,0,0,0,0,0 -o preview.png enclosure.scad

# printable STL of the housing
openscad -D 'view="shell"' -o housing.stl enclosure.scad
```

## Open items before printing

- [ ] Measure the real Whisplay panel active area + position (`disp_*` in params)
- [ ] Measure PiSugar 3 battery thickness; confirm header stack height
- [ ] Buy MCP23017 + tactile switches; set real button sizes/positions
- [ ] Split into printable front + back halves with a lip/screw bosses
- [ ] Port cutouts: PiSugar USB-C charge, (optional) Pi micro-USB
- [ ] Real button mechanism: tactile + printed caps + RGB-LED light pipe
- [ ] Mic holes over the WM8960 mics; tune speaker grille position
- [ ] Internal mounting (screw posts to the board's 58×23 M2.5 holes)
