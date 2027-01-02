# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Bake the Y700 glass picker into one background and small state overlays."""

import argparse
from functools import lru_cache
from pathlib import Path

import numpy as np
from PIL import Image, ImageDraw, ImageFilter, ImageFont, ImageOps


SRC = Path(__file__).resolve().parent
MEDIUM_FONT = Path("C:/Windows/Fonts/Noto Sans SC Medium (TrueType).otf")
BOLD_FONT = Path("C:/Windows/Fonts/Noto Sans SC Bold (TrueType).otf")
SIZE = (3040, 1904)
INK = "#17183e"
MUTED = "#464770"
WHITE = (255, 255, 255)
VIOLET = (89, 76, 242)
CARDS = [(150, 594, 516, 512), (730, 594, 516, 512)]
POWER = (150, 1214, 436, 138)
STATUS = (636, 1214, 610, 138)
TRACK = (648, 1312, 586, 14)
RAIL_COLOR = "#c1badc"
PADDING = 30


@lru_cache(None)
def font(size, bold=False):
    return ImageFont.truetype(str(BOLD_FONT if bold else MEDIUM_FONT), size)


def label(canvas, position, text, size, color=INK, bold=False, left=False):
    """Align by actual ink bounds, independent of the CJK font's line box."""
    x, y = position
    face = font(size, bold)
    l, t, r, b = face.getbbox(text)
    x -= l if left else (l + r) // 2
    y -= (t + b) // 2
    ImageDraw.Draw(canvas).text((x, y), text, font=face, fill=color)


def pixels(values):
    return Image.fromarray(np.clip(values + 0.5, 0, 255).astype(np.uint8))


def mix(original, color, amount):
    alpha = np.clip(np.asarray(amount, np.float32), 0, 1)[..., None]
    return original + (np.asarray(color, np.float32) - original) * alpha


def smooth(start, end, value):
    a = np.clip((value - start) / (end - start), 0, 1)
    return a * a * (3 - 2 * a)


def grid(w, h):
    return np.arange(w, dtype=np.float32)[None, :] + 0.5, np.arange(h, dtype=np.float32)[:, None] + 0.5


def wallpaper():
    original = Image.open(SRC.parent / "wallpaper.jpg").convert("RGB")
    if original.size != (1536, 1024):
        raise ValueError("The artwork mask is specific to the supplied 1536 x 1024 Legion poster.")
    photo = np.asarray(original, np.float32)
    x, y = grid(*original.size)

    # The poster's type block occupies the picker area. Follow the silhouette
    # of the hair, display and keyboard to preserve the illustration.
    mask = Image.new("L", original.size)
    ImageDraw.Draw(mask).polygon([
        (0, 0), (747, 0), (745, 176), (729, 245), (762, 278), (773, 356),
        (723, 377), (693, 401), (657, 436), (603, 457), (587, 526),
        (574, 557), (650, 582), (675, 652), (674, 719), (629, 747), (0, 726),
    ], fill=255)
    cutout = np.asarray(mask.filter(ImageFilter.GaussianBlur(9)), np.float32) / 255
    # The last letter of the headline and its underline touch the hair.
    # Select the purple print, not the light hair immediately behind it.
    print_area = (x > 620) & (x < 785) & (y > 269) & (y < 396)
    ink = print_area & (photo[..., 2] - photo[..., 1] > 48)
    ink |= (x > 610) & (x < 710) & (y > 379) & (y < 394)
    ink_mask = pixels(ink * 255).filter(ImageFilter.MaxFilter(13)).filter(ImageFilter.GaussianBlur(1.75))
    cutout = np.maximum(cutout, np.asarray(ink_mask, np.float32) / 255)
    field = mix(np.array([191, 197, 249], np.float32), [239, 238, 255], smooth(0, 250, y))
    field = mix(field, [255, 221, 247], np.exp(-((x - 497) / 245)**2 - ((y - 204) / 190)**2))
    field = mix(field, [133, 205, 255], np.exp(-((x - 42) / 305)**2 - ((y - 450) / 172)**2))
    field = mix(field, [181, 158, 248], np.exp(-((x - 301) / 270)**2 - ((y - 555) / 156)**2))
    # Broad translucent folds pick up the violet and blue of the tablet screen.
    wave = y - (419 - 119 * np.cos(x / 148 + 1.25))
    field = mix(field, [117, 106, 251], smooth(-2, 3, wave) * np.exp(-np.abs(wave) / 83) * 0.82)
    field = mix(field, WHITE, np.exp(-(wave / 2)**2) * 0.83)
    wave = y - (407 + 115 * np.cos(x / 132 + 0.09))
    field = mix(field, [243, 150, 248], smooth(-4, 2, wave) * np.exp(-np.abs(wave) / 123) * 0.74)
    field = mix(field, WHITE, np.exp(-(wave / 3)**2) * 0.78)
    wave = y - (471 + 76 * np.cos(x / 175 + 1.55))
    field = mix(field, [186, 216, 255], smooth(-1, 3, wave) * np.exp(-np.abs(wave) / 75) * 0.78)
    field = mix(field, WHITE, np.exp(-(wave / 1.2)**2) * 0.72)
    field = mix(field, [242, 234, 253], smooth(567, 724, y))
    field = mix(field, [244, 241, 251], smooth(558, 705, x))
    # Blend back into the untouched upper room, clear of its logos.
    cutout *= 1 - smooth(503, 735, x) * smooth(195, 108, y)
    photo = mix(photo, field, cutout)

    # The bottom ad copy lies on the desk. Keep the computer in focus above
    # the darker, optically softened area behind the hardware key legend.
    desk = np.asarray(pixels(photo).filter(ImageFilter.GaussianBlur(30)), np.float32)
    bottom = smooth(818, 878, y) * np.maximum(smooth(492, 440, x), smooth(1105, 1155, x))
    photo = mix(photo, desk, bottom)
    photo = mix(photo, (23, 18, 64), smooth(745, 978, y) * 0.8)
    image = ImageOps.fit(pixels(photo), SIZE, Image.Resampling.LANCZOS, centering=(0.5, 0))

    # Reuse the actual printed brand marks at a smaller size.
    tag = original.crop((48, 42, 226, 101)).resize((240, 80), Image.Resampling.LANCZOS)
    image.paste(tag, (150, 111))
    word = original.crop((249, 44, 484, 100)).convert("L")
    alpha = word.point(lambda v: (v - 180) * 255 / 62).resize((317, 76), Image.Resampling.LANCZOS)
    image.paste(INK, (419, 111, 736, 187), alpha)
    return image


def distance(x, y, width, height, radius):
    dx = np.abs(x - width / 2) - (width / 2 - radius)
    dy = np.abs(y - height / 2) - (height / 2 - radius)
    return np.hypot(np.maximum(dx, 0), np.maximum(dy, 0)) + np.minimum(np.maximum(dx, dy), 0) - radius


def glass(canvas, rect, radius, selected=False, accent=VIOLET):
    """Bake edge refraction, specular rims, shadow and a translucent interior."""
    left, top, w, h = rect
    pad = PADDING
    box = (left - pad, top - pad, left + w + pad, top + h + pad)
    crop = canvas.crop(box)
    x, y = grid(*crop.size)
    x, y = x - pad, y - pad
    edge = distance(x, y, w, h, radius)
    normal_y, normal_x = np.gradient(edge)
    under = np.asarray(crop, np.float32)
    shadow = distance(x, y - 10, w, h, radius)
    outside = mix(under, (41, 25, 111), 0.2 * smooth(20, -9, shadow))
    if selected:
        outside = mix(outside, accent, 0.36 * smooth(pad, 0, edge))
        outside = mix(outside, WHITE, smooth(11, 9, edge))
        outside = mix(outside, accent, smooth(8, 6, edge))

    inside = np.maximum(-edge, 0)
    bevel = min(28, radius * 0.32)
    bend = np.exp(-inside / bevel) * np.cos(inside / bevel * 1.6)
    lens_x = np.clip(x + pad - normal_x * bend * 92, 0, crop.width - 1).astype(int)
    lens_y = np.clip(y + pad - normal_y * bend * 92, 0, crop.height - 1).astype(int)
    sharp = np.asarray(crop.filter(ImageFilter.GaussianBlur(2)), np.float32)
    soft = np.asarray(crop.filter(ImageFilter.GaussianBlur(14)), np.float32)
    pane = mix(soft[lens_y, lens_x], sharp[lens_y, lens_x], np.exp(-inside / 20))
    pane = mix(pane, WHITE, 0.21 + 0.18 * (1 - y / h)**2 + 0.09 * selected)
    pane = mix(pane, accent, 0.04 * selected)
    light = (-normal_x * 0.55 - normal_y * 0.84)
    pane = mix(pane, (81, 68, 166), np.exp(-(inside / 11)**2) * (0.26 - 0.09 * light))
    pane = mix(pane, WHITE, np.exp(-((inside - 11) / 6)**2) * (0.22 + 0.27 * light))
    pane = mix(pane, WHITE, np.exp(-inside / 2.1) * (0.76 + 0.5 * light**2))
    pane = mix(pane, WHITE, smooth(5, 1.5, inside) * (0.75 + light * 0.24))
    pane = mix(pane, WHITE, np.exp(-((x / w + 0.54 * y / h - 0.19) / 0.26)**2) * 0.3)
    # Narrow, curved reflections on the glass follow the corner radii.
    specular = np.exp(-((inside - 7) / 4.2)**2) * (0.6 + 0.4 * np.cos(8 * (x / w - y / h)))
    pane = mix(pane, WHITE, specular * 0.61)
    result = mix(outside, pane, smooth(0.65, -0.65, edge))
    canvas.paste(pixels(result), box[:2])


def overlay_icon(canvas, icon, center, size, shadow_color):
    icon = icon.resize((size, size), Image.Resampling.LANCZOS)
    x, y = center[0] - size // 2, center[1] - size // 2
    shadow = Image.new("L", (size + 80, size + 80))
    shadow.paste(icon.getchannel("A"), (40, 53))
    shadow = shadow.filter(ImageFilter.GaussianBlur(12)).point(lambda v: v * 0.3)
    canvas.paste(shadow_color, (x - 40, y - 40, x + size + 40, y + size + 40), shadow)
    canvas.paste(icon, (x, y), icon)


def android_icon():
    """Green Android head lit from above, with recessed eyes and rounded antennae."""
    x, y = grid(640, 640)
    u = (x - 320) / 300
    v = (y - 512) / 301
    depth = np.sqrt(np.maximum(0, 1 - u**2 - v**2))
    # Antennae as two cylinders with rounded ends.
    ax = np.abs(x - 320) - 154
    ay = y - 252
    t = np.clip((ax * 68 - ay * 125) / (68**2 + 125**2), 0, 1)
    rod = np.hypot(ax - t * 68, ay + t * 125)
    metal = mix(np.array([0, 133, 94], np.float32), [105, 253, 151], smooth(18, 2, rod))
    metal = mix(metal, [187, 255, 207], np.exp(-((ax - t * 68 + np.sign(u) * 6) / 6)**2) * 0.57)
    head = mix(np.array([2, 144, 100], np.float32), [54, 226, 118],
               np.clip(-0.26 * u - 0.48 * v + 0.72 * depth, 0, 1))
    head = mix(head, [183, 255, 162], np.exp(-((u + 0.34)**2 + (v + 0.71)**2) * 5) * 0.79)
    head = mix(head, [0, 116, 106], smooth(-0.12, 0, v) * 0.42)
    head = mix(head, [133, 255, 230], (1 - depth)**3 * 0.67)
    eye = np.hypot((np.abs(u) - 0.45) / 0.082, (v + 0.34) / 0.104)
    head = mix(head, [7, 91, 83], np.exp(-((eye - 1) / 0.11)**2) * 0.52)
    head = mix(head, [12, 30, 47], smooth(1, 0.95, eye))
    head = mix(head, [51, 65, 80], smooth(0.96, 0.47, eye) * smooth(-0.34, -0.43, v))
    silhouette = np.maximum(np.hypot(u, v) - 1, v)
    cap = smooth(0.002, -0.002, silhouette)
    icon = pixels(mix(metal, head, cap))
    icon.putalpha(pixels(255 * np.maximum(cap, smooth(20, 18, rod))))
    return icon


def finder_icon():
    """Split-tone Finder face with a curved profile and gloss on the upper edge."""
    x, y = grid(640, 640)
    u, v = x / 640, y / 640
    outline = (np.abs(u * 2 - 1)**4.5 + np.abs(v * 2 - 1)**4.5)**(1 / 4.5)
    blue = mix(np.array([70, 219, 255], np.float32), [22, 87, 246], smooth(0, 0.93, v))
    blue = mix(blue, [156, 246, 255], np.exp(-((u - 0.26)**2 + (v - 0.08)**2) / 0.046) * 0.58)
    ice = mix(np.array([252, 255, 255], np.float32), [178, 220, 255], v**1.8)
    profile = np.where(v < 0.55, 0.417 + (v - 0.55)**2 * 0.49, 0.535 + (v - 0.63)**2 * 0.36)
    face = mix(blue, ice, smooth(-0.003, 0.003, u - profile))
    face = mix(face, [16, 65, 191], smooth(0.92, 1, outline) * 0.24 * v)
    face = mix(face, WHITE, smooth(0.966, 1, outline) * 0.75)
    icon = pixels(face)
    draw = ImageDraw.Draw(icon)
    for cx in [165, 474]:
        draw.rounded_rectangle((cx - 16, 148, cx + 16, 255), radius=16, fill="#112150")
    for i in range(-192, 193):
        cx, cy = 320 + i, round(473 - 71 * (i / 192)**2)
        draw.ellipse((cx - 14, cy - 14, cx + 14, cy + 14), fill="#112150")
    icon.putalpha(pixels(255 * smooth(0.996, 0.991, outline)))
    return icon


def draw_check(canvas, cx, cy):
    mark = Image.new("RGBA", (240, 240))
    pen = ImageDraw.Draw(mark)
    pen.ellipse((3, 3, 236, 236), fill="#6155ef", outline="#ffffff", width=9)
    points = [(63, 120), (104, 161), (177, 82)]
    pen.line(points, fill="white", width=24, joint="curve")
    for x, y in points:
        pen.ellipse((x - 12, y - 12, x + 12, y + 12), fill="white")
    mark = mark.resize((70, 70), Image.Resampling.LANCZOS)
    canvas.paste(mark, (cx - 35, cy - 35), mark)


def draw_card(canvas, index, icon, selected):
    x, y, w, h = CARDS[index]
    middle = x + w // 2
    glass(canvas, CARDS[index], radius=108, selected=selected)
    if index == 0:
        overlay_icon(canvas, icon, (middle, y + 182), 298, "#126354")
        name, details = "Android", "安卓系统   ·   Slot A"
    else:
        overlay_icon(canvas, icon, (middle, y + 182), 208, "#183c9d")
        name, details = "macOS", "版本 27.3   ·   Slot B"
    label(canvas, (middle, y + 348), name, 78, bold=True)
    label(canvas, (middle, y + 434), details, 36, MUTED)
    if selected:
        draw_check(canvas, x + w - 69, y + 69)


def power_symbol(size, color):
    symbol = Image.new("RGBA", (160, 160))
    pen = ImageDraw.Draw(symbol)
    pen.arc((11, 17, 149, 155), -60, 240, fill=color, width=16)
    pen.rounded_rectangle((72, 3, 88, 82), 8, fill=color)
    return symbol.resize((size, size), Image.Resampling.LANCZOS)


def draw_power(canvas, selected):
    x, y, w, h = POWER
    glass(canvas, POWER, radius=h // 2, selected=selected, accent=(225, 45, 88))
    color = "#bc1b43" if selected else INK
    icon = power_symbol(51, color)
    canvas.paste(icon, (x + 50, y + 42), icon)
    label(canvas, (x + 127, y + 68), "关机", 43, color, left=True)
    label(canvas, (x + 237, y + 71), "Shut Down", 30, color, left=True)


def controls(canvas):
    # Key descriptions stay visible while the countdown and selection change.
    legend = [
        (655, "音量键切换", "Volume ± to switch"),
        (1412, "电源键确认", "Power to confirm"),
        (2118, "双音量键翻转并保存", "Both volume keys to flip & save"),
    ]
    for i, (x, title, sub) in enumerate(legend):
        label(canvas, (x, 1730), title, 39, "white", left=True)
        label(canvas, (x, 1791), sub, 31, "#e1e1ff", left=True)
        key = Image.new("RGBA", (328, 328))
        draw = ImageDraw.Draw(key)
        draw.rounded_rectangle((5, 5, 322, 322), 97, fill=(255, 255, 255, 28),
                               outline=(255, 255, 255, 190), width=9)
        if i == 1:
            key.alpha_composite(power_symbol(176, "white"), (76, 76))
        elif i == 0:
            for y in (111, 218):
                draw.rounded_rectangle((91, y - 10, 237, y + 10), 10, fill="white")
            draw.rounded_rectangle((154, 38, 174, 184), 10, fill="white")
        else:
            draw.arc((77, 75, 251, 249), -104, 188, fill="white", width=20)
            draw.polygon([(51, 119), (131, 145), (74, 203)], fill="white")
        key = key.resize((95, 95), Image.Resampling.LANCZOS)
        canvas.paste(key, (x - 132, 1712), key)


MESSAGES = [
    ("PAUSED", "倒计时已暂停", "Countdown paused"),
    ("FLIPPED", "已翻转并保存", "Screen flipped and saved"),
    ("RESTORED", "已恢复方向并保存", "Orientation restored and saved"),
    ("FLIP_FAILED", "已翻转，保存失败", "Screen flipped, save failed"),
    ("ANDROID", "正在重启至 Android…", "Rebooting to Android…"),
    ("OFF", "正在关机…", "Shutting down…"),
    ("MACOS", "正在启动 macOS…", "Starting macOS…"),
    ("USB_ON", "正在启动 macOS…", "Starting macOS • USB 3.0 on"),
    ("USB_READY", "正在启动 macOS…", "Starting macOS • USB 3.0 ready"),
]


def status_image(background, message=None, seconds=None):
    x, y, w, h = STATUS
    result = background.crop((x, y, x + w, y + h))
    if message:
        label(result, (w // 2, 40), message[1], 40, bold=True)
        label(result, (w // 2, 102), message[2], 32, MUTED)
    else:
        label(result, (w // 2, 43), f"{seconds} 秒后自动启动   ·   Auto-boot in {seconds}s", 35)
        tx, ty, tw, th = TRACK
        tx, ty = tx - x, ty - y
        ImageDraw.Draw(result).rounded_rectangle((tx, ty, tx + tw - 1, ty + th - 1), th // 2, RAIL_COLOR)
    return result


def render():
    background = wallpaper()
    label(background, (150, 366), "选择启动系统", 98, bold=True, left=True)
    label(background, (152, 482), "Choose an operating system", 44, MUTED, left=True)
    controls(background)

    icons = [android_icon(), finder_icon()]
    highlights = []
    for item, rect in enumerate([*CARDS, POWER]):
        x, y, w, h = rect
        bounds = (x - PADDING, y - PADDING, x + w + PADDING, y + h + PADDING)
        active = background.copy()
        if item < 2:
            draw_card(active, item, icons[item], True)
            draw_card(background, item, icons[item], False)
        else:
            draw_power(active, True)
            draw_power(background, False)
        highlights.append((active.crop(bounds), bounds[:2]))

    banners = [status_image(background, message=m) for m in MESSAGES]
    banners += [status_image(background, seconds=s) for s in range(9)]
    tx, ty, tw, th = TRACK
    bar = banners[-1].crop((tx - STATUS[0], ty - STATUS[1], tx - STATUS[0] + tw, ty - STATUS[1] + th))
    ImageDraw.Draw(bar).rounded_rectangle((0, 0, tw - 1, th - 1), th // 2, VIOLET)
    # Once the tip recedes it is on the gray rail instead of the wallpaper.
    tip = Image.new("RGB", (th, th), RAIL_COLOR)
    ImageDraw.Draw(tip).ellipse((0, 0, th - 1, th - 1), VIOLET)
    tip = tip.crop((th // 2, 0, th, th))

    # Store each column contiguously for sequential writes to the portrait GOP.
    data = bytearray()

    def tile(image, origin):
        x, y = origin
        offset = len(data)
        data.extend(image.transpose(Image.Transpose.TRANSPOSE).tobytes())
        return f"{{{offset}, {x}, {y}, {image.width}, {image.height}}}"

    header = [
        "/* Generated by render_assets.py. RGB888 offsets are in bytes. */",
        "typedef struct { uint32_t offset; uint16_t x, y, w, h; } Tile;",
        "enum {",
        *(f"    STATUS_{name}," for name, _, _ in MESSAGES),
        "    STATUS_COUNTDOWN",
        "};",
        "static const Tile backdrop = " + tile(background, (0, 0)) + ";",
        "static const Tile highlight[] = {",
        *(f"    {tile(image, pos)}," for image, pos in highlights),
        "};",
        "static const Tile banner[] = {",
        *(f"    {tile(image, STATUS[:2])}," for image in banners),
        "};",
        "static const Tile progress = " + tile(bar, TRACK[:2]) + ";",
        "static const Tile moving_tip = " + tile(tip, (0, 0)) + ";",
    ]
    (SRC / "menu_assets.rgb").write_bytes(data)
    (SRC / "menu_assets.h").write_text("\n".join(header) + "\n", encoding="ascii", newline="\n")
    print(f"Rendered {len(data):,} bytes for {len(highlights)} choices and {len(banners)} banners.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--medium", type=Path, default=MEDIUM_FONT, help="Noto Sans SC Medium font")
    parser.add_argument("--bold", type=Path, default=BOLD_FONT, help="Noto Sans SC Bold font")
    args = parser.parse_args()
    MEDIUM_FONT, BOLD_FONT = args.medium, args.bold
    for path in (MEDIUM_FONT, BOLD_FONT):
        if not path.is_file():
            parser.error(f"Font not found: {path}. Set --medium and --bold to local font files.")
    render()
