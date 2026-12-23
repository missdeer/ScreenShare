# Generates hpclient.ico: clean multi-resolution Windows application icon for hpclient.
import math
import os
import struct
from io import BytesIO
from PIL import Image, ImageChops, ImageDraw, ImageFilter


def lerp(a, b, t):
    return a + (b - a) * t


def clamp(v, lo, hi):
    return max(lo, min(hi, v))


def make_gradient_bg(size):
    """Diagonal deep-cobalt to azure gradient with a subtle luminous top-right glow."""
    img = Image.new("RGBA", (size, size), (0, 0, 0, 0))
    px = img.load()
    # Bottom-left -> Mid -> Top-right palette
    c0 = (15, 42, 92)     # #0F2A5C deep cobalt
    c1 = (26, 92, 208)    # #1A5CD0 royal blue
    c2 = (44, 166, 232)   # #2CA6E8 crisp sky-cyan
    inv = 1.0 / max(1, size - 1)
    for y in range(size):
        ny = y * inv
        for x in range(size):
            nx = x * inv
            # Diagonal progress from bottom-left (0,1) to top-right (1,0)
            t = clamp(0.55 * nx + 0.45 * (1.0 - ny), 0.0, 1.0)
            if t < 0.55:
                u = t / 0.55
                r = lerp(c0[0], c1[0], u)
                g = lerp(c0[1], c1[1], u)
                b = lerp(c0[2], c1[2], u)
            else:
                u = (t - 0.55) / 0.45
                r = lerp(c1[0], c2[0], u)
                g = lerp(c1[1], c2[1], u)
                b = lerp(c1[2], c2[2], u)
            # Subtle radial glow near top-right for depth
            dx = nx - 0.82
            dy = ny - 0.16
            glow = math.exp(-(dx * dx + dy * dy) * 4.5) * 24.0
            px[x, y] = (
                int(clamp(r + glow * 0.5, 0, 255)),
                int(clamp(g + glow * 0.85, 0, 255)),
                int(clamp(b + glow, 0, 255)),
                255,
            )
    return img


def draw_rounded_line_arrow(draw, x0, x1, y, head_w, head_h, stroke, color, pointing_right=True):
    """Draws a crisp horizontal arrow with rounded stroke ends and chevron head."""
    r = stroke / 2.0
    if pointing_right:
        shaft_end = x1 - stroke * 0.35
        tip_x = x1
        wing_x = x1 - head_w
    else:
        shaft_end = x0 + stroke * 0.35
        tip_x = x0
        wing_x = x0 + head_w

    # Shaft
    if pointing_right:
        shaft_end = x1 - stroke * 0.2
        sx0, sx1 = x0, shaft_end
    else:
        shaft_end = x0 + stroke * 0.2
        sx0, sx1 = shaft_end, x1
    draw.rounded_rectangle([sx0, y - r, sx1, y + r], radius=r, fill=color)

    # Chevron arms using thick lines + rounded joints
    pts_top = [(wing_x, y - head_h), (tip_x, y)]
    pts_bot = [(wing_x, y + head_h), (tip_x, y)]
    for p0, p1 in (pts_top, pts_bot):
        draw.line([p0, p1], fill=color, width=int(round(stroke)))
        for px, py in (p0, p1):
            draw.ellipse([px - r, py - r, px + r, py + r], fill=color)


def make_screen_fill(w, h):
    """Subtle deep-navy vertical gradient for the foreground display glass."""
    img = Image.new("RGBA", (w, h), (0, 0, 0, 0))
    px = img.load()
    top = (22, 56, 114)
    bot = (10, 28, 64)
    inv = 1.0 / max(1, h - 1)
    for y in range(h):
        t = y * inv
        c = (int(lerp(top[0], bot[0], t)), int(lerp(top[1], bot[1], t)), int(lerp(top[2], bot[2], t)), 255)
        for x in range(w):
            px[x, y] = c
    return img


def render_icon(target_size):
    """Renders the hpclient icon at target_size using 4x-8x supersampling."""
    scale = 4 if target_size >= 128 else 8
    S = target_size * scale
    u = S / 256.0  # unit in 256px design space

    # Slight stroke boost and tighter outer padding for small icon sizes (16/24px)
    small_boost = 1.24 if target_size <= 24 else (1.08 if target_size <= 32 else 1.0)
    pad = (10.0 if target_size <= 24 else 16.0) * u
    rad = (48.0 if target_size <= 24 else 52.0) * u

    canvas = Image.new("RGBA", (S, S), (0, 0, 0, 0))
    box = [pad, pad, S - pad, S - pad]

    # Soft outer drop shadow (visible on 32px and larger)
    if target_size >= 32:
        shadow_mask = Image.new("L", (S, S), 0)
        ImageDraw.Draw(shadow_mask).rounded_rectangle(
            [pad, pad + 4.0 * u, S - pad, S - pad + 4.0 * u], radius=rad, fill=72
        )
        shadow_mask = shadow_mask.filter(ImageFilter.GaussianBlur(radius=6.0 * u))
        shadow = Image.new("RGBA", (S, S), (6, 18, 44, 255))
        shadow.putalpha(shadow_mask)
        canvas = Image.alpha_composite(canvas, shadow)

    bg_grad = make_gradient_bg(256).resize((S, S), Image.Resampling.BICUBIC)
    badge_mask = Image.new("L", (S, S), 0)
    ImageDraw.Draw(badge_mask).rounded_rectangle(box, radius=rad, fill=255)
    bg_grad.putalpha(badge_mask)
    canvas = Image.alpha_composite(canvas, bg_grad)

    # Subtle inner rim highlight on badge
    rim = Image.new("RGBA", (S, S), (0, 0, 0, 0))
    rim_draw = ImageDraw.Draw(rim)
    rim_w = max(1, int(round(2.5 * u)))
    rim_draw.rounded_rectangle(
        [pad + rim_w * 0.5, pad + rim_w * 0.5, S - pad - rim_w * 0.5, S - pad - rim_w * 0.5],
        radius=rad - rim_w * 0.5,
        outline=(255, 255, 255, 52),
        width=rim_w,
    )
    canvas = Image.alpha_composite(canvas, rim)

    # 2. Rear/Remote Display (upper-left, frosted glass style)
    r_x0, r_y0, r_x1, r_y1 = 42.0 * u, 46.0 * u, 162.0 * u, 132.0 * u
    r_rad = 15.0 * u
    r_stroke = max(1, int(round(7.5 * u * small_boost)))

    rear = Image.new("RGBA", (S, S), (0, 0, 0, 0))
    rear_draw = ImageDraw.Draw(rear)
    rear_draw.rounded_rectangle(
        [r_x0, r_y0, r_x1, r_y1],
        radius=r_rad,
        fill=(185, 232, 255, 56),
        outline=(185, 234, 255, 230),
        width=r_stroke,
    )
    canvas = Image.alpha_composite(canvas, rear)

    # 3. Foreground/Local Display (lower-right, bold white frame + deep gradient screen)
    f_x0, f_y0, f_x1, f_y1 = 92.0 * u, 94.0 * u, 214.0 * u, 180.0 * u
    f_rad = 15.0 * u
    f_stroke = max(1, int(round(9.5 * u * small_boost)))

    # Soft shadow cast by foreground display onto the rear display
    fg_shadow_mask = Image.new("L", (S, S), 0)
    ImageDraw.Draw(fg_shadow_mask).rounded_rectangle(
        [f_x0 - 2.0 * u, f_y0 + 5.0 * u, f_x1 + 2.0 * u, f_y1 + 7.0 * u],
        radius=f_rad,
        fill=125,
    )
    fg_shadow_mask = fg_shadow_mask.filter(ImageFilter.GaussianBlur(radius=7.0 * u))
    fg_shadow_mask = ImageChops.multiply(fg_shadow_mask, badge_mask)
    fg_shadow = Image.new("RGBA", (S, S), (5, 16, 42, 255))
    fg_shadow.putalpha(fg_shadow_mask)
    canvas = Image.alpha_composite(canvas, fg_shadow)

    # Deep navy gradient interior for foreground display
    screen_grad = make_screen_fill(64, 64).resize((S, S), Image.Resampling.BICUBIC)
    screen_mask = Image.new("L", (S, S), 0)
    ImageDraw.Draw(screen_mask).rounded_rectangle([f_x0, f_y0, f_x1, f_y1], radius=f_rad, fill=255)
    screen_grad.putalpha(screen_mask)
    canvas = Image.alpha_composite(canvas, screen_grad)

    # Crisp pure white display frame + minimal stand pill + bidirectional arrows
    fg = Image.new("RGBA", (S, S), (0, 0, 0, 0))
    fg_draw = ImageDraw.Draw(fg)
    fg_draw.rounded_rectangle(
        [f_x0, f_y0, f_x1, f_y1],
        radius=f_rad,
        outline=(255, 255, 255, 255),
        width=f_stroke,
    )

    # Minimal sleek monitor stand pill below the foreground display
    stand_cx = (f_x0 + f_x1) * 0.5
    stand_w = 56.0 * u
    stand_h = 9.0 * u * small_boost
    stand_y0 = f_y1 + 11.0 * u
    fg_draw.rounded_rectangle(
        [stand_cx - stand_w * 0.5, stand_y0, stand_cx + stand_w * 0.5, stand_y0 + stand_h],
        radius=stand_h * 0.5,
        fill=(255, 255, 255, 240),
    )

    # 4. Crisp bidirectional remote connection arrows inside foreground screen
    inner_cx = (f_x0 + f_x1) * 0.5
    inner_cy = (f_y0 + f_y1) * 0.5
    arrow_span = 54.0 * u
    arrow_gap = 12.5 * u
    arrow_stroke = 7.4 * u * small_boost
    head_w = 13.0 * u * (1.05 if target_size <= 24 else 1.0)
    head_h = 11.0 * u * (1.05 if target_size <= 24 else 1.0)

    # Top arrow pointing right (luminous cyan: remote video stream)
    draw_rounded_line_arrow(
        fg_draw,
        inner_cx - arrow_span * 0.5,
        inner_cx + arrow_span * 0.5,
        inner_cy - arrow_gap,
        head_w,
        head_h,
        arrow_stroke,
        (78, 214, 255, 255),
        pointing_right=True,
    )
    # Bottom arrow pointing left (crisp white: remote control input)
    draw_rounded_line_arrow(
        fg_draw,
        inner_cx - arrow_span * 0.5,
        inner_cx + arrow_span * 0.5,
        inner_cy + arrow_gap,
        head_w,
        head_h,
        arrow_stroke,
        (255, 255, 255, 255),
        pointing_right=False,
    )

    canvas = Image.alpha_composite(canvas, fg)
    return canvas.resize((target_size, target_size), Image.Resampling.LANCZOS)


def encode_bmp_dib(img):
    """Encodes an RGBA image as a 32-bit BGRA ICO DIB (BITMAPINFOHEADER + pixels + AND mask)."""
    w, h = img.size
    rgba = img.tobytes("raw", "RGBA")
    # ICO DIBs are stored bottom-up, BGRA, with height = 2 * h in the header.
    rows = []
    stride = w * 4
    for y in range(h - 1, -1, -1):
        row = bytearray(stride)
        src_off = y * stride
        for x in range(w):
            r = rgba[src_off + x * 4]
            g = rgba[src_off + x * 4 + 1]
            b = rgba[src_off + x * 4 + 2]
            a = rgba[src_off + x * 4 + 3]
            row[x * 4] = b
            row[x * 4 + 1] = g
            row[x * 4 + 2] = r
            row[x * 4 + 3] = a
        rows.append(bytes(row))
    # 1-bpp AND mask padded to 4-byte boundary per row (all zeros since 32-bit alpha is used)
    and_stride = ((w + 31) // 32) * 4
    and_mask = bytes(and_stride * h)
    header = struct.pack(
        "<IiiHHIIiiII",
        40,           # biSize
        w,            # biWidth
        h * 2,        # biHeight (XOR + AND)
        1,            # biPlanes
        32,           # biBitCount
        0,            # biCompression (BI_RGB)
        len(rows) * stride + len(and_mask),
        0, 0, 0, 0,
    )
    return header + b"".join(rows) + and_mask


def write_ico(path, images):
    """Writes a standard Windows multi-resolution .ico (PNG for 256px, 32-bit DIB for smaller)."""
    blobs = []
    for img in images:
        w, h = img.size
        if w >= 256:
            buf = BytesIO()
            img.save(buf, format="PNG", optimize=True)
            blobs.append((w, h, buf.getvalue()))
        else:
            blobs.append((w, h, encode_bmp_dib(img)))

    header = struct.pack("<HHH", 0, 1, len(blobs))
    offset = 6 + 16 * len(blobs)
    entries = []
    for w, h, data in blobs:
        entries.append(
            struct.pack(
                "<BBBBHHII",
                0 if w >= 256 else w,
                0 if h >= 256 else h,
                0,   # color count
                0,   # reserved
                1,   # planes
                32,  # bpp
                len(data),
                offset,
            )
        )
        offset += len(data)
    with open(path, "wb") as f:
        f.write(header)
        for e in entries:
            f.write(e)
        for _, _, data in blobs:
            f.write(data)


def main():
    sizes = [16, 24, 32, 48, 64, 128, 256]
    images = [render_icon(s) for s in sizes]
    out_path = os.path.join(os.path.dirname(__file__), "hpclient.ico")
    write_ico(out_path, images)
    print(f"wrote {out_path} ({os.path.getsize(out_path)} bytes, sizes={sizes})")


if __name__ == "__main__":
    main()
