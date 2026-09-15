# FS Dedup Cleaner application icon

The product icon communicates verified duplicate cleanup without using deletion imagery:

- dark-slate rounded-square application tile;
- teal safety shield;
- two overlapping pale file cards;
- one restrained amber verification check.

`fs_dedup_cleaner.svg` is the deterministic 1024-unit master. `fs_dedup_cleaner-small.svg`
is the simplified small-frame source used at 16, 20, 24, 32, 40, and 48 pixels. The
multi-frame `fs_dedup_cleaner.ico` contains individually rendered 32-bit RGBA frames at
16, 20, 24, 32, 40, 48, 64, 96, 128, and 256 pixels.

## Palette

- background: `#1E3A43` to `#0D1D23`;
- teal: `#5DDBC2`, `#24BEA1`, `#007D6A`;
- paper: `#FFFFFF` to `#E1E9E8`;
- verification amber: `#F2B134`.

## Exploration specification

Six 1024 by 1024 transparent-background raster concepts were generated with a fixed
palette and evaluated at 256, 64, 48, 32, 24, 20, and 16 pixels on light and dark
Windows-like backgrounds:

1. two offset files enclosed by a flat shield;
2. two offset files enclosed by a subtly layered shield;
3. a centered shield over two staggered files;
4. a shield over staggered files with a corner check;
5. symmetric file cards defining shield negative space;
6. offset file cards whose combined silhouette forms a shield.

The flat enclosed-shield concept was selected because its shield, duplicate-file pair,
and verification cue remained the clearest combined mark at taskbar and tray sizes. The
generated raster was used only as a visual reference; no generated pixels are embedded in
the application.

## Regeneration

Render the small SVG for frames up to 48 pixels and the master SVG for frames from 64 to
256 pixels with Qt SVG using antialiasing and a transparent `QImage::Format_RGBA8888`
surface. Package the exact rendered frames into a PNG-compressed Windows ICO. Validate
that every frame decodes as RGBA, includes transparent and opaque alpha, and has no RGB
fringe in fully transparent pixels.
