# Number Nine logo and release artwork

The mark is a 9 whose tail is a red chili pepper. The 9 is for Number Nine, and the pepper for Number Nine's "Pepper"
co-processor graphics boards (from 1986), after which releases 3.0.0 to 4.5.0 are named (5.0.0 to 6.0.0 are named
after Number Nine's Imagine 128, 7.0.0 and 7.5.0 after its Ticket to Ride chip). The bowl is woven in the Plaid tartan.

## Release ticket ("Ticket to Ride", 7.0.0 and 7.5.0)

`ticket-to-ride.svg` and `ticket-to-ride-1600.png` / `-800.png` are the picture at the top of the README and on the release page: a cinema
ticket in the Plaid tartan with the release's name, after the Ticket to Ride (T2R) chip of Number Nine's Revolution 3D
card of 1997. They are 1600×780, a little under 2:1, with a transparent background, and fall under the same terms as
the logo (see Licence below; typefaces: see below). The copyright claimed is in the drawing. No rights are claimed in
the names Number Nine, Ticket to Ride, T2R or Rockchip, which appear on it to name the release and the chips the driver
is for; neither Number Nine's successors nor Rockchip had a part in it.

## Files
| File | Use |
|---|---|
| `number-nine-lockup.svg` / `-dark.svg` | header (mark + wordmark + tagline), light / dark backgrounds; the README's header up to 7.0.0 |
| `number-nine-lockup-notagline.svg` / `-dark.svg` | header where the tagline doesn't fit |
| `number-nine-mark.svg` | the mark alone, large (≥ 128 px): plaid bowl |
| `number-nine-mark-navy.svg` / `-peach.svg` | the mark at small sizes (≤ 64 px) on light / dark backgrounds |
| `number-nine-*.png` | pre-rendered: lockups 800 and 2000 px wide; mark 512 / 256 (plaid), 128 / 64 / 32 (navy, peach) |
| `ticket-to-ride.svg`, `ticket-to-ride-1600.png` / `-800.png` | the release ticket (above), with 7.5.0 on its stub; 7.0.0's is in the `v7.0.0` tag |

The mark is taller than wide (about 5:7, the pepper tail hangs below the 9), so the mark PNGs are named by width:
`-512` is 512×717. For a square icon, centre it on a square canvas. GitHub's social preview is not read from the
repository; upload a 1280×640 image under Settings → Social preview.

All text is converted to outlines, so the SVGs render the same everywhere with no fonts installed.

## README header (switches with GitHub's light/dark theme)
```html
<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/branding/number-nine-lockup-dark.svg">
    <img src="docs/branding/number-nine-lockup.svg" alt="Number Nine" width="560">
  </picture>
</p>
```

## Colours
Plaid navy `#1B2A55` · deep navy `#0E1736` · peach `#F3E2B8` · ARMED orange `#E85020` · tagline grey `#586079`
(dark: `#9AA3BD`) · pepper red `#FF5A36 → #E0261B → #9E1310` · stem green `#6CC04A → #2F7D25`.

## Typefaces (outlined in the artwork)
Logo: the wordmark is Big Shoulders Display ExtraBold, the tagline Instrument Sans Regular. Both are under the SIL Open
Font License 1.1, which permits their use in logos. Release ticket: Cooper Black, Stencil, Orator and OCR-A in Adobe's
versions, which are not under an open licence; the artwork holds their outlines only. No font files or font software
are distributed here.

## Licence
The Number Nine logo files and the release ticket in docs/branding/ (SVG and PNG) are © 2026 defcom5-rockchip, all
rights reserved. They may be used to refer to this project — for example in articles, reviews, package listings or link
previews. Scaling, converting between SVG and PNG and placing them on any background are fine; changes to the artwork,
colours or proportions are modifications. Copies of this repository (forks, mirrors, source archives, packages) may
include these files unchanged, but a fork published under another name must not use them as its own. Any other use,
including modified versions or use for another project, needs permission: ask in an issue at
https://github.com/defcom5-rockchip/rockchip-vaapi/issues. These files are not covered by the LGPL-2.1-or-later licence,
which covers the rest of the repository.

The name is a tribute to Number Nine Computer Corporation / Number Nine Visual Technology (1982–2000), whose graphics
boards the releases are named after. This project is not affiliated with or endorsed by that company or the successors
to its assets, nor by Rockchip; Rockchip is a trademark of its owner.
