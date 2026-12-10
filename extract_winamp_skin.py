import os
import sys
import zipfile
from PIL import Image

DEFAULT_WSZ = "base-2.91.wsz"
OUT_HEADER = "src/winamp_sprites.h"

# (name, bmp_filename, crop_box or None for full image)
SPRITES = [
    ("wa_main_bg",    "MAIN.BMP",     (0, 0, 275, 116)),
    ("wa_titlebar",   "TITLEBAR.BMP", (27, 0, 302, 14)),
    ("wa_prev_up",    "CBUTTONS.BMP", (0,  0, 23,  18)),
    ("wa_prev_dn",    "CBUTTONS.BMP", (0, 18, 23,  36)),
    ("wa_play_up",    "CBUTTONS.BMP", (23, 0, 46,  18)),
    ("wa_play_dn",    "CBUTTONS.BMP", (23,18, 46,  36)),
    ("wa_pause_up",   "CBUTTONS.BMP", (46, 0, 69,  18)),
    ("wa_pause_dn",   "CBUTTONS.BMP", (46,18, 69,  36)),
    ("wa_stop_up",    "CBUTTONS.BMP", (69, 0, 92,  18)),
    ("wa_stop_dn",    "CBUTTONS.BMP", (69,18, 92,  36)),
    ("wa_next_up",    "CBUTTONS.BMP", (92, 0, 115, 18)),
    ("wa_next_dn",    "CBUTTONS.BMP", (92,18, 115, 36)),
    ("wa_vol_knob",   "VOLUME.BMP",   (15, 422, 29, 433)),
    ("wa_shuf_off",   "SHUFREP.BMP",  (28,  0, 75, 15)),
    ("wa_shuf_on",    "SHUFREP.BMP",  (28, 30, 75, 45)),
    ("wa_rep_off",    "SHUFREP.BMP",  (0,   0, 28, 15)),
    ("wa_rep_on",     "SHUFREP.BMP",  (0,  30, 28, 45)),
    ("wa_pos_knob",   "POSBAR.BMP",   (248, 0, 277, 10)),
    ("wa_eq_off",     "SHUFREP.BMP",  (0,  61, 23, 73)),
    ("wa_eq_on",      "SHUFREP.BMP",  (0,  73, 23, 85)),
    ("wa_pl_off",     "SHUFREP.BMP",  (23, 61, 46, 73)),
    ("wa_pl_on",      "SHUFREP.BMP",  (23, 73, 46, 85)),
]


def to_rgb565_c(name, img):
  img = img.convert("RGB")
  w, h = img.size
  pixels = []
  for y in range(h):
    for x in range(w):
      r, g, b = img.getpixel((x, y))
      rgb565 = ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3)
      # Note: If colors look inverted on your screen, swap hi and lo below
      lo = rgb565 & 0xFF
      hi = (rgb565 >> 8) & 0xFF
      pixels.append(f"0x{lo:02x}, 0x{hi:02x}")
  data_str = ", ".join(pixels)
  return f"""
const LV_ATTRIBUTE_MEM_ALIGN uint8_t {name}_map[] = {{ {data_str} }};
const lv_img_dsc_t {name} = {{
  .header = {{
    .cf = LV_IMG_CF_TRUE_COLOR,
    .always_zero = 0,
    .reserved = 0,
    .w = {w},
    .h = {h},
  }},
  .data_size = {w * h * 2},
  .data = {name}_map,
}};
"""


def main():
  wsz_path = sys.argv[1] if len(sys.argv) > 1 else DEFAULT_WSZ
  if not os.path.isfile(wsz_path):
    print(f"Error: Skin archive not found: {wsz_path}", file=sys.stderr)
    print(f"Usage: python3 {sys.argv[0]} [skin.wsz]", file=sys.stderr)
    sys.exit(1)

  with zipfile.ZipFile(wsz_path, "r") as z:
    names = {os.path.basename(f).upper(): f for f in z.namelist()}
    out = ["#pragma once", "#include <lvgl.h>"]
    for spr_name, bmp_file, box in SPRITES:
      with z.open(names[bmp_file]) as f:
        im = Image.open(f)
        if box:
          im = im.crop(box)
        out.append(to_rgb565_c(spr_name, im))

  with open(OUT_HEADER, "w") as f:
    f.write("\n".join(out))
  print(
      f"Generated {OUT_HEADER} from {wsz_path} ({os.path.getsize(OUT_HEADER)}"
      " bytes)"
  )


if __name__ == "__main__":
  main()
