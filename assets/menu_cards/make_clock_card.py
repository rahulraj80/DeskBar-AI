#!/usr/bin/env python3
"""Build the CLOCK menu card (136x146 RGBA) for the DeskBar-AI main menu.

Composition, not redesign: the frame, border and accent lines are copied from
the existing CLIMATE card pixel for pixel, the content area is repainted with
the card background, and a new label + icon are drawn on top. Everything is
drawn at 4x and downsampled, which is the only way to get clean 2px strokes on
this panel.
"""
from PIL import Image, ImageDraw, ImageFont, ImageFilter

SRC = '/tmp/climate_card.png'
OUT = '/tmp/card/clock_card.png'
S = 4                     # supersample factor
W, H = 136, 146
BG = (8, 16, 24, 255)
CYAN = (0, 230, 255, 255)     # icon stroke
WHITE = (230, 242, 255, 255)  # label
CLOUD = (0, 230, 255, 255)    # cloud stroke (same cyan as the ring)
STROKE = 2.2
GLOW = (0, 230, 255)

base = Image.open(SRC).convert('RGBA')
bgc = Image.new('RGBA', (W, H), BG)
base.paste(bgc.crop((4, 8, 132, 141)), (4, 8))   # repaint the interior only

def blank():
    return Image.new('RGBA', (W * S, H * S), (0, 0, 0, 0))

def circle_outline(draw, cx, cy, r, colour, width):
    draw.ellipse([(cx - r) * S, (cy - r) * S, (cx + r) * S, (cy + r) * S],
                 outline=colour if False else None)  # placeholder, see below

# --- icon -------------------------------------------------------------------
icon = blank()
d = ImageDraw.Draw(icon)

def ring(cx, cy, r, colour, width=STROKE):
    d.ellipse([(cx - r) * S, (cy - r) * S, (cx + r) * S, (cy + r) * S],
              outline=colour, width=int(round(width * S)))

def line(x1, y1, x2, y2, colour, width=STROKE):
    d.line([x1 * S, y1 * S, x2 * S, y2 * S], fill=colour, width=int(round(width * S)))
    # round caps: PIL has no cap style, so cap the ends with dots
    rr = width * S / 2.0
    for (x, y) in ((x1, y1), (x2, y2)):
        d.ellipse([x * S - rr, y * S - rr, x * S + rr, y * S + rr], fill=colour)

# clock: ring + hands (minute up, hour right) - centred on the card
CLK = (68, 33)
ring(CLK[0], CLK[1], 16, CYAN)
line(CLK[0], CLK[1], CLK[0], CLK[1] - 10, CYAN)       # minute hand, 12
line(CLK[0], CLK[1], CLK[0] + 7, CLK[1] + 3, CYAN)    # hour hand, between 3 and 4

# cloud: three bumps on a flat base, drawn as a closed 2px outline
cloud = Image.new('L', (W * S, H * S), 0)
cd = ImageDraw.Draw(cloud)
cd.ellipse([(50 - 10) * S, (68 - 10) * S, (50 + 10) * S, (68 + 10) * S], fill=255)
cd.ellipse([(69 - 13) * S, (64 - 13) * S, (69 + 13) * S, (64 + 13) * S], fill=255)
cd.ellipse([(86 - 10) * S, (68 - 10) * S, (86 + 10) * S, (68 + 10) * S], fill=255)
cd.rounded_rectangle([40 * S, 66 * S, 96 * S, 78 * S], radius=7 * S, fill=255)
cloud = cloud.filter(ImageFilter.GaussianBlur(0))  # keep hard edges
inner = cloud.filter(ImageFilter.MinFilter(2 * int(round(1.9 * S / 2)) + 1))
outline = Image.new('L', cloud.size, 0)
outline.paste(cloud.point(lambda v: 255 if v > 127 else 0))
inner_pt = inner.point(lambda v: 255 if v > 127 else 0)
outline = Image.composite(Image.new('L', outline.size, 0), outline, inner_pt)

cloud_layer = Image.new('RGBA', outline.size, CLOUD)
cloud_layer.putalpha(outline)
icon = Image.alpha_composite(icon, cloud_layer)

# --- glow + composite -------------------------------------------------------
alpha = icon.split()[3]
glow_alpha = alpha.filter(ImageFilter.GaussianBlur(2.4 * S)).point(lambda v: int(v * 0.36))
glow = Image.new('RGBA', icon.size, GLOW)
glow.putalpha(glow_alpha)

stage = blank()
stage = Image.alpha_composite(stage, glow)
stage = Image.alpha_composite(stage, icon)
stage_small = stage.resize((W, H), Image.LANCZOS)
base = Image.alpha_composite(base, stage_small)

# --- label ------------------------------------------------------------------
FONT = '/usr/share/fonts/truetype/freefont/FreeSansBold.ttf'
SIZE, TRACK = 14, -0.75
text = 'CLOCK'
font = ImageFont.truetype(FONT, SIZE * S)
track = TRACK * S
label = blank()
dl = ImageDraw.Draw(label)
widths = [font.getlength(ch) for ch in text]
total = sum(widths) + track * (len(text) - 1)
x = (W * S - total) / 2.0
probe = Image.new('L', (W * S, H * S), 0)
dp = ImageDraw.Draw(probe)
for ch, cw in zip(text, widths):
    dp.text((x, 100 * S), ch, fill=255, font=font)
    x += cw + track
bb = probe.getbbox()
# cap height of this font at this size, to sit the label on rows 124..133
cap = bb[3] - bb[1]
top = int(round(124 * S + (10 * S - cap) / 2.0)) - (bb[1] - 100 * S)
label = blank()
dl = ImageDraw.Draw(label)
x = (W * S - total) / 2.0
for ch, cw in zip(text, widths):
    dl.text((x, top), ch, fill=WHITE, font=font)
    x += cw + track
base = Image.alpha_composite(base, label.resize((W, H), Image.LANCZOS))

base.save(OUT)
print('wrote', OUT, base.size)
