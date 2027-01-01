"""Draws every file in ui/src-tauri/icons from two pixel grids: 16x16, and 20x20 for 125% scaling.

Needs Pillow. Run from anywhere: python tools/icon.py
"""
from pathlib import Path

from PIL import Image, ImageColor

PALETTE = {
    ".": "#00000000",
    "B": "#232827",  # outline
    "A": "#FFFFFF",  # case
    "G": "#D4D0C8",  # case shadow
    "g": "#8C8A7E",  # stand
    "1": "#472E7E",  # sky, top to bottom
    "2": "#7A3B8E",
    "3": "#B74D8E",
    "4": "#E8896B",
    "M": "#33215F",  # mountains
    "T": "#1F7A7A",  # grass
    "W": "#FFFFFF",  # disc
    "c": "#8FD3F0",
    "p": "#F0A6DC",
    "Y": "#F2C14E",
}
GRID16 = """
.BBBBBBBBBBBBBB.
BAAAAAAAAAAAAAAB
BA111111111111GB
BA2222222WWW22GB
BA22M222WcWYW2GB
BA2MMM33WW3WW3GB
BAMMMMM3WpWcW3GB
BAMMMMMM4WWW44GB
BAMMMMMMMM4MMMGB
BATTTTTTTTTTTTGB
BAGGGGGGGGGGGGGB
.BBBBBBBBBBBBBB.
.....BggggB.....
...BBBGGGGBBB...
...BAAAAAAGGB...
...BBBBBBBBBB...
"""
GRID20 = """
.BBBBBBBBBBBBBBBBBB.
BAAAAAAAAAAAAAAAAAAB
BA1111111111111111GB
BA1111111111WWW111GB
BA222222222WcWWW22GB
BA22222222WccWYYW2GB
BA222M2222WWW2WWW2GB
BA33MMM333WppWccW3GB
BA3MMMMM333WWWcW33GB
BAMMMMMMM333WWW333GB
BAMMMMMMMM444M4444GB
BAMMMMMMMMM4MMM444GB
BATTTTTMMMMMMMTTTTGB
BATTTTTTTTTTTTTTTTGB
BAGGGGGGGGGGGGGGGGGB
.BBBBBBBBBBBBBBBBBB.
.......BggggB.......
....BBBBGGGGBBBB....
....BAAAAAAAAGGB....
....BBBBBBBBBBBB....
"""


def draw(grid: str) -> Image.Image:
    rows = grid.split()
    size = len(rows)
    assert all(len(row) == size for row in rows), [len(row) for row in rows]
    image = Image.new("RGBA", (size, size))
    for y, row in enumerate(rows):
        for x, letter in enumerate(row):
            image.putpixel((x, y), ImageColor.getcolor(PALETTE[letter], "RGBA"))
    return image


def main() -> None:
    small, medium = draw(GRID16), draw(GRID20)
    padded = Image.new("RGBA", (24, 24))
    padded.paste(medium, (2, 2))

    def times(image: Image.Image, scale: int) -> Image.Image:
        return image.resize((image.width * scale, image.height * scale), Image.Resampling.NEAREST)

    # Whole-number scaling only, so that every pixel stays square and sharp.
    frames = [small, medium, padded] + [times(small, 2), times(medium, 2)] + [times(small, n) for n in (3, 4, 8, 16)]
    out = Path(__file__).resolve().parent.parent / "ui/src-tauri/icons"
    frames[-1].save(out / "icon.ico", sizes=[frame.size for frame in frames], append_images=frames[:-1])
    times(small, 2).save(out / "32x32.png")
    times(small, 8).save(out / "128x128.png")
    times(small, 32).save(out / "icon.png")


if __name__ == "__main__":
    main()
