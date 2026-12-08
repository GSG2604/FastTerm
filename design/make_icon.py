"""Icon candidates and the final .ico.

  make_icon.py            renders every candidate to design/preview/*.png and design/preview/sheet.png
  make_icon.py final A    writes design/icon.svg and src/fastterm.ico from candidate A
"""
import io
import os
import subprocess
import sys
import tempfile

from PIL import Image, ImageDraw, ImageFont

HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.join(HERE, "preview")
EDGE = os.path.join(os.environ["ProgramFiles(x86)"], "Microsoft", "Edge", "Application", "msedge.exe")
SIZES = [16, 20, 24, 32, 40, 48, 64, 128, 256]

TILE = """<defs>
<linearGradient id="t" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="#20262e"/><stop offset="1" stop-color="#0c0f13"/></linearGradient>
<linearGradient id="a" x1="0" y1="0" x2="1" y2="0"><stop offset="0" stop-color="#ff7a1a"/><stop offset="1" stop-color="#ffc53d"/></linearGradient>
</defs>
<rect x="{m}" y="{m}" width="{w}" height="{w}" rx="{r}" fill="url(#t)"/>
<rect x="{m2}" y="{m2}" width="{w2}" height="{w2}" rx="{r2}" fill="none" stroke="#ffffff" stroke-opacity=".12" stroke-width="3"/>"""


def tile(m=10):
    return TILE.format(m=m, w=256 - 2 * m, r=54, m2=m + 1.5, w2=256 - 2 * m - 3, r2=52.5)


def svg(body):
    return f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 256 256">{body}</svg>'


def cand_a(px):
    """prompt chevron with a speed trail behind it, block cursor in front"""
    small = px <= 24
    if small:
        return svg(tile(0) + '<path d="M62 62 L136 128 L62 194" fill="none" stroke="url(#a)" stroke-width="40" '
                   'stroke-linejoin="miter"/><rect x="150" y="164" width="66" height="34" fill="#f4f1ea"/>')
    trail = ""
    for dx, op in ((-52, .16), (-28, .34)):
        trail += (f'<path d="M{84 + dx} 70 L{142 + dx} 128 L{84 + dx} 186" fill="none" stroke="#ff7a1a" '
                  f'stroke-opacity="{op}" stroke-width="22"/>')
    return svg(tile() + trail + '<path d="M92 66 L154 128 L92 190" fill="none" stroke="url(#a)" stroke-width="28"/>'
               '<rect x="160" y="168" width="52" height="24" fill="#f4f1ea"/>')


def cand_b(px):
    """chevron made of terminal cells, each with its own color: what this terminal is good at"""
    cols = ["#b5391c", "#e4571b", "#ff7a1a", "#ff9d2e", "#ffc53d", "#ffe08a"]
    cells = [(0, 0), (1, 1), (2, 2), (1, 3), (0, 4)]
    if px > 64:
        s, x0, y0, gap = 34, 40, 43, 4
    else:  # small sizes: cells on whole pixels
        u = 256 / px
        c = max(3, int(px * 0.16 + 0.5))
        s, gap = c * u, (u if c >= 8 else 0)
        x0, y0 = ((px - 5 * c - (c // 2 if px >= 24 else 0)) // 2) * u, ((px - 5 * c) // 2) * u
    body = tile(10 if px > 24 else 0)
    for layer in range(3):
        for (cx, cy) in cells:
            body += (f'<rect x="{x0 + (cx + layer) * s}" y="{y0 + cy * s}" width="{s - gap}" height="{s - gap}" '
                     f'fill="{cols[min(5, layer * 2 + (cx > 0))]}" shape-rendering="crispEdges"/>')
    if px >= 24:
        body += (f'<rect x="{x0 + 4 * s}" y="{y0 + 4 * s}" width="{s * 1.2}" height="{s - gap}" fill="#f4f1ea" '
                 'shape-rendering="crispEdges"/>')
    return svg(body)


def cand_c(px):
    """a window whose prompt is a bolt: direct line, no middle layer"""
    body = tile(10 if px > 24 else 0)
    if px > 32:
        body += ('<circle cx="46" cy="50" r="8" fill="#ff7a1a"/><circle cx="72" cy="50" r="8" fill="#f4f1ea" fill-opacity=".35"/>'
                 '<rect x="10" y="74" width="236" height="3" fill="#fff" fill-opacity=".12"/>')
        body += ('<path d="M128 92 L66 166 L112 166 L96 222 L164 142 L116 142 Z" fill="url(#a)"/>'
                 '<rect x="160" y="192" width="54" height="22" fill="#f4f1ea"/>')
    else:
        body += ('<path d="M132 26 L44 148 L108 148 L88 232 L186 110 L118 110 Z" fill="url(#a)"/>'
                 '<rect x="156" y="186" width="68" height="36" fill="#f4f1ea"/>')
    return svg(body)


CANDS = {"A": cand_a, "B": cand_b, "C": cand_c}


def render(svg_text, px):
    """SVG -> RGBA image of px, drawn at 4x by headless Edge and reduced"""
    big = max(256, px * 4)
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as d:
        page, shot = os.path.join(d, "p.html"), os.path.join(d, "p.png")
        with open(page, "w", encoding="utf-8") as f:
            f.write(f'<style>*{{margin:0}}svg{{display:block;width:{big}px;height:{big}px}}</style>{svg_text}')
        subprocess.run([EDGE, "--headless=new", "--disable-gpu", "--hide-scrollbars", f"--user-data-dir={d}\\u",
                        "--default-background-color=00000000", f"--window-size={max(big, 600)},{max(big, 600)}",
                        f"--screenshot={shot}", "file:///" + page.replace("\\", "/")], capture_output=True, timeout=60)
        im = Image.open(shot).convert("RGBA").crop((0, 0, big, big))
        return im.resize((px, px), Image.LANCZOS)


def main():
    os.makedirs(OUT, exist_ok=True)
    if len(sys.argv) > 2 and sys.argv[1] == "final":
        c = CANDS[sys.argv[2].upper()]
        with open(os.path.join(HERE, "icon.svg"), "w", encoding="utf-8") as f:
            f.write(c(256))
        ims = [render(c(s), s) for s in SIZES]
        path = os.path.join(os.path.dirname(HERE), "src", "fastterm.ico")
        ims[-1].save(path, format="ICO", sizes=[(s, s) for s in SIZES], append_images=ims[:-1])
        print(path, os.path.getsize(path))
        return
    show = [256, 48, 32, 24, 16]
    sheet = Image.new("RGB", (900, 310 * len(CANDS)), "#202020")
    d = ImageDraw.Draw(sheet)
    font = ImageFont.truetype("segoeui.ttf", 22)
    for row, (name, c) in enumerate(CANDS.items()):
        y = 310 * row
        d.rectangle((600, y, 900, y + 310), fill="#f3f3f3")
        d.text((14, y + 8), name, font=font, fill="#ffffff")
        ims = {s: render(c(s), s) for s in show}
        ims[256].save(os.path.join(OUT, f"{name}.png"))
        sheet.paste(ims[256], (40, y + 30), ims[256])
        for bx in (320, 620):
            x = bx
            for s in show[1:]:
                sheet.paste(ims[s], (x, y + 60), ims[s])
                x += s + 18
            z = ims[16].resize((96, 96), Image.NEAREST)  # 16 px enlarged
            sheet.paste(z, (bx, y + 140), z)
            z = ims[32].resize((128, 128), Image.NEAREST)
            sheet.paste(z, (bx + 116, y + 140), z)
    sheet.save(os.path.join(OUT, "sheet.png"))
    print(os.path.join(OUT, "sheet.png"))


main()
