"""Contact sheet of the PPM frames of a host run: python montage.py RUN_DIR OUT.png [COLUMNS]"""
import glob
import os
import sys

from PIL import Image, ImageDraw

files = sorted(glob.glob(os.path.join(sys.argv[1], 'frame*.ppm')))
cols = int(sys.argv[3]) if len(sys.argv) > 3 else 4
ims = [Image.open(f).convert('RGB') for f in files]
if not ims:
    sys.exit('no frames')
w = max(i.width for i in ims)
h = max(i.height for i in ims)
rows = (len(ims) + cols - 1) // cols
sheet = Image.new('RGB', (cols * w, rows * (h + 14)), (40, 40, 40))
d = ImageDraw.Draw(sheet)
for k, (f, im) in enumerate(zip(files, ims)):
    x, y = (k % cols) * w, (k // cols) * (h + 14)
    sheet.paste(im, (x, y + 14))
    d.text((x + 2, y + 1), os.path.basename(f)[5:-4], fill=(255, 255, 0))
sheet.save(sys.argv[2])
print(len(ims), 'frames ->', sys.argv[2])
