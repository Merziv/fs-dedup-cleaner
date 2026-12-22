# Application icon

Two file cards on a teal shield, with an amber check mark, over a dark rounded tile.

- `fs_dedup_cleaner.svg`: the main drawing, 1024 units wide
- `fs_dedup_cleaner-small.svg`: a simpler version for small sizes
- `fs_dedup_cleaner.ico`: what the app uses, 32-bit RGBA at 16, 20, 24, 32, 40, 48,
  64, 96, 128 and 256 px

## Colors

| Part | Color |
| --- | --- |
| Background | `#1E3A43` to `#0D1D23` |
| Teal | `#5DDBC2`, `#24BEA1`, `#007D6A` |
| Paper | `#FFFFFF` to `#E1E9E8` |
| Amber | `#F2B134` |

## Rebuilding the .ico

Render the small SVG for sizes up to 48 px and the main one from 64 px up. Use Qt SVG
with antialiasing on a transparent `QImage::Format_RGBA8888` image, then pack the frames
into a PNG-compressed ICO. Fully transparent pixels should have no color fringe.
