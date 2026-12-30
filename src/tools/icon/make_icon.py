"""Step 33: makes the app icon (exe, shortcuts, installer) from the player's own upscaled game art.

Input : builds/runtime/user/hires/77C8A1B54C54DD7B.png (the AI-upscaled loading screen, Step 22; made on this
        PC from the player's game files - local only)
Output: builds/generated/torchlight.ico (16..256 px). The build embeds it into the exes when it exists.
Nothing here or in the output goes into src/ or anywhere shareable. Only writes the new file (an older
icon is kept as torchlight.ico.previous).

Usage: python -I make_icon.py [--no-pause]
"""
import os, sys
from PIL import Image, ImageDraw

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))))
ART = ROOT + r'\builds\runtime\UserData\hires\77C8A1B54C54DD7B.png'
OUT = ROOT + r'\builds\generated\torchlight.ico'
FACE = (2293, 1207, 1500)  # centre x, centre y, square size in the 4096 px art (the ogre's face)


def main():
    ok = False
    try:
        im = Image.open(ART).convert('RGBA')
        cx, cy, s = FACE
        face = im.crop((cx - s // 2, cy - s // 2, cx + s // 2, cy + s // 2)).resize((512, 512), Image.LANCZOS)
        # rounded square with the gold frame of the game's menus
        mask = Image.new('L', (512, 512), 0)
        ImageDraw.Draw(mask).rounded_rectangle((8, 8, 503, 503), radius=72, fill=255)
        icon = Image.new('RGBA', (512, 512), (0, 0, 0, 0))
        icon.paste(face, (0, 0), mask)
        d = ImageDraw.Draw(icon)
        d.rounded_rectangle((8, 8, 503, 503), radius=72, outline=(120, 88, 44, 255), width=16)
        d.rounded_rectangle((20, 20, 491, 491), radius=62, outline=(214, 168, 86, 255), width=6)
        os.makedirs(os.path.dirname(OUT), exist_ok=True)
        if os.path.exists(OUT):
            os.replace(OUT, OUT + '.previous')
        icon.save(OUT, sizes=[(16, 16), (24, 24), (32, 32), (48, 48), (64, 64), (128, 128), (256, 256)])
        ok = True
    except Exception as e:
        print('Error:', e)
    print('Report: %s %s' % (OUT, 'written' if ok else 'NOT written'))
    if '--no-pause' not in sys.argv:
        input('Press Enter to close.')


if __name__ == '__main__':
    main()
