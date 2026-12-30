"""Draws icons/updater.ico. Needs Pillow. Each size is rendered separately for sharpness."""
import os
from PIL import Image, ImageDraw
SIZES = [16, 20, 24, 28, 32, 40, 48, 256]
W = (255, 255, 255, 255)
im = Image.new("RGBA", (1024, 1024))
d = ImageDraw.Draw(im)
d.rounded_rectangle((0, 0, 1023, 1023), 230, fill=(13, 116, 90, 255))       # green, arrow into a tray
d.rectangle((452, 170, 572, 480), fill=W)
d.polygon([(290, 440), (734, 440), (512, 680)], fill=W)
d.line([(210, 640), (210, 820), (814, 820), (814, 640)], fill=W, width=100, joint="curve")
ims = [im.resize((s, s), Image.LANCZOS) for s in SIZES]
ims[-1].save(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "icons", "updater.ico"),
             sizes=[(s, s) for s in SIZES], append_images=ims[:-1])
