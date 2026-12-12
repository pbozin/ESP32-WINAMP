#include <Arduino.h>
#include <SPI.h>
#include <TFT_eSPI.h>
#include <lvgl.h>
#include <vector>
#include <algorithm>
#include "AudioTools.h"
#include "AudioTools/Disk/AudioSourceSDFAT.h"
#include "AudioTools/AudioCodecs/CodecMP3Helix.h"
#include "esp_bt.h"
#include "BluetoothA2DPSource.h"
#include "winamp_sprites.h"

#if defined(ST7796_DRIVER)
#define SCREEN_W TFT_WIDTH
#define SCREEN_H TFT_HEIGHT
#else
#define SCREEN_W TFT_HEIGHT
#define SCREEN_H TFT_WIDTH
#endif

#define VIS_W 78
#define VIS_H 16
static uint8_t vis_cbuf[LV_CANVAS_BUF_SIZE_INDEXED_2BIT(VIS_W, VIS_H)];
uint8_t vis_heights[16] = {0};

TFT_eSPI tft = TFT_eSPI();

SPIClass sdSPI(VSPI);
SdSpiConfig sdCfg(SYS_SD_CS, DEDICATED_SPI, SD_SCK_MHZ(20), &sdSPI);
AudioSourceSDFAT source("/", "mp3", sdCfg);

BluetoothA2DPSource *a2dp_source = nullptr;
MP3DecoderHelix *decoder = nullptr;
EncodedAudioStream *dec_stream = nullptr;
RingBuffer<uint8_t> *pcm_ring = nullptr;

struct TrackItem {
  int sd_index;
  String display;
  uint16_t duration_sec;
};
std::vector<TrackItem> playlist;

char speaker_name[32] = {0};

Stream *mp3_file = nullptr;
int track_count = 0;
int current_track_idx = 0;
volatile float current_volume = 0.5f;
volatile float current_balance = 0.5f;
volatile bool is_playing = false;
volatile int16_t live_peak = 0;
bool shuffle_on = false;
bool repeat_on = true;

bool show_remaining_time = false;
uint32_t track_start_ms = 0;
uint32_t paused_elapsed_ms = 0;
uint32_t track_total_bytes = 0;
uint32_t track_audio_offset = 0;
uint32_t track_duration_sec = 0;
bool user_seeking = false;

static lv_obj_t *eq_curve_line = nullptr;
static lv_point_t eq_curve_pts[10];

static lv_disp_draw_buf_t draw_buf;
static lv_color_t *buf1 = nullptr;

volatile float eq_preamp_gain = 1.0f;
lv_obj_t *slider_preamp = nullptr;

lv_obj_t *eq_panel, *btn_eq, *btn_pl, *pl_panel;
bool showing_eq = false;

volatile float eq_bass_gain = 1.0f;
volatile float eq_mid_gain  = 1.0f;
volatile float eq_treb_gain = 1.0f;
int8_t eq_bands[10] = {50, 50, 50, 50, 50, 50, 50, 50, 50, 50};

lv_obj_t *lbl_title, *lbl_time_min, *lbl_time_sec, *lbl_kbps, *lbl_khz, *lbl_bt, *lbl_bat;
lv_obj_t *slider_vol, *slider_bal, *slider_pos, *playlist_list;
lv_obj_t *btn_shuf, *btn_rep, *vis_canvas;

uint16_t get_mp3_duration_sec(Stream *s) {
  if (!s) return 0;
  File32 *file = static_cast<File32 *>(s);
  if (!file || !file->isOpen()) return 0;

  uint32_t fileSize = file->fileSize();
  if (fileSize < 128) return 0;

  uint8_t buf[512];
  uint32_t audioOffset = 0;

  file->seekSet(0);
  if (file->read(buf, 10) != 10) {
    file->seekSet(0);
    return 0;
  }

  if (buf[0] == 'I' && buf[1] == 'D' && buf[2] == '3') {
    uint8_t ver = buf[3];
    uint32_t tagSize = ((uint32_t)(buf[6] & 0x7F) << 21) |
                       ((uint32_t)(buf[7] & 0x7F) << 14) |
                       ((uint32_t)(buf[8] & 0x7F) << 7)  |
                       ((uint32_t)(buf[9] & 0x7F));
    audioOffset = 10 + tagSize;

    if (ver >= 3) {
      uint32_t scanLimit = (tagSize < 4096) ? tagSize : 4096;
      uint32_t pos = 10;
      while (pos + 10 < 10 + scanLimit) {
        file->seekSet(pos);
        if (file->read(buf, 10) != 10 || buf[0] == 0) break;

        uint32_t frameSize = (ver == 4)
            ? (((uint32_t)(buf[4] & 0x7F) << 21) | ((uint32_t)(buf[5] & 0x7F) << 14) |
               ((uint32_t)(buf[6] & 0x7F) << 7)  | ((uint32_t)(buf[7] & 0x7F)))
            : (((uint32_t)buf[4] << 24) | ((uint32_t)buf[5] << 16) |
               ((uint32_t)buf[6] << 8)  | ((uint32_t)buf[7]));

        if (frameSize == 0 || pos + 10 + frameSize > 10 + tagSize) break;

        if (memcmp(buf, "TLEN", 4) == 0 && frameSize > 1 && frameSize < 32) {
          char tlenStr[32] = {0};
          file->read((uint8_t *)tlenStr, frameSize);
          uint32_t ms = strtoul(tlenStr + 1, nullptr, 10);
          if (ms > 0) {
            file->seekSet(0);
            return (uint16_t)(ms / 1000);
          }
        }
        pos += 10 + frameSize;
      }
    }
  }

  uint16_t duration = 0;
  if (audioOffset < fileSize) {
    uint32_t audioEnd = fileSize;
    if (fileSize > audioOffset + 128) {
      file->seekSet(fileSize - 128);
      if (file->read(buf, 3) == 3 && buf[0] == 'T' && buf[1] == 'A' && buf[2] == 'G') {
        audioEnd -= 128;
      }
    }

    file->seekSet(audioOffset);
    size_t bytesRead = file->read(buf, sizeof(buf));

    static const uint16_t brV1L3[16] = {0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0};
    static const uint16_t brV2L3[16] = {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0};
    static const uint16_t srTable[4][3] = {
      {11025, 12000, 8000}, {0, 0, 0}, {22050, 24000, 16000}, {44100, 48000, 32000}
    };

    bool foundXing = false;
    uint32_t firstAudioPos = audioOffset;

    for (size_t i = 0; i + 4 <= bytesRead; i++) {
      if (buf[i] != 0xFF || (buf[i + 1] & 0xE0) != 0xE0) continue;
      uint8_t verBits = (buf[i + 1] >> 3) & 0x03;
      uint8_t layer   = (buf[i + 1] >> 1) & 0x03;
      uint8_t brIdx   = (buf[i + 2] >> 4) & 0x0F;
      uint8_t srIdx   = (buf[i + 2] >> 2) & 0x03;
      uint8_t chMode  = (buf[i + 3] >> 6) & 0x03;

      if (verBits == 1 || layer != 1 || brIdx == 0 || brIdx == 15 || srIdx == 3) continue;

      firstAudioPos = audioOffset + i;
      uint32_t sampleRate = srTable[verBits][srIdx];
      bool isMpeg1 = (verBits == 3);
      uint16_t samplesPerFrame = isMpeg1 ? 1152 : 576;

      size_t xingOffset = i + 4 + (isMpeg1 ? (chMode == 3 ? 17 : 32) : (chMode == 3 ? 9 : 17));
      if (xingOffset + 12 <= bytesRead &&
          (memcmp(&buf[xingOffset], "Xing", 4) == 0 || memcmp(&buf[xingOffset], "Info", 4) == 0) &&
          (buf[xingOffset + 7] & 0x01)) {
        uint32_t frames = ((uint32_t)buf[xingOffset + 8] << 24) | ((uint32_t)buf[xingOffset + 9] << 16) |
                          ((uint32_t)buf[xingOffset + 10] << 8) | ((uint32_t)buf[xingOffset + 11]);
        if (frames > 0 && sampleRate > 0) {
          duration = (uint16_t)(((uint64_t)frames * samplesPerFrame) / sampleRate);
          foundXing = true;
        }
      }
      break;
    }

    if (!foundXing && audioEnd > firstAudioPos + 512) {
      uint32_t midPos = firstAudioPos + (audioEnd - firstAudioPos) / 2;
      file->seekSet(midPos);
      bytesRead = file->read(buf, sizeof(buf));
      for (size_t i = 0; i + 4 <= bytesRead; i++) {
        if (buf[i] != 0xFF || (buf[i + 1] & 0xE0) != 0xE0) continue;
        uint8_t verBits = (buf[i + 1] >> 3) & 0x03;
        uint8_t layer   = (buf[i + 1] >> 1) & 0x03;
        uint8_t brIdx   = (buf[i + 2] >> 4) & 0x0F;
        uint8_t srIdx   = (buf[i + 2] >> 2) & 0x03;
        if (verBits == 1 || layer != 1 || brIdx == 0 || brIdx == 15 || srIdx == 3) continue;

        bool isMpeg1 = (verBits == 3);
        uint32_t bitrateBps = (uint32_t)(isMpeg1 ? brV1L3[brIdx] : brV2L3[brIdx]) * 1000;
        if (bitrateBps > 0) {
          duration = (uint16_t)(((uint64_t)(audioEnd - firstAudioPos) * 8) / bitrateBps);
          break;
        }
      }
    }
  }

  file->seekSet(0);
  return duration;
}

void update_eq_curve() {
  if (!eq_curve_line) return;
  int preamp_val = slider_preamp ? lv_slider_get_value(slider_preamp) : 50;
  int preamp_shift = map(preamp_val, 0, 100, 4, -4);

  for (int b = 0; b < 10; b++) {
    eq_curve_pts[b].x = 4 + b * 12;
    int y = map(eq_bands[b], 0, 100, 17, 1) + preamp_shift;
    eq_curve_pts[b].y = constrain(y, 1, 17);
  }
  lv_line_set_points(eq_curve_line, eq_curve_pts, 10);
  lv_obj_invalidate(eq_curve_line);
}

bool get_bt_name(char *btName, size_t maxLen) {
  if (maxLen == 0) return false;

  auto btFile = source.getAudioFs().open("/BT.CFG", O_RDONLY);
  if (!btFile) {
    return false;
  }

  size_t len = btFile.readBytesUntil('\n', btName, maxLen - 1);
  btName[len] = '\0';

  if (len > 0 && btName[len - 1] == '\r') {
    btName[len - 1] = '\0';
  }

  btFile.close();
  return true;
}

int32_t get_bt_audio_data(Frame *frame, int32_t frame_count) {
  if (!pcm_ring || !is_playing) {
    memset(frame, 0, frame_count * sizeof(Frame));
    live_peak = 0;
    return frame_count;
  }
  int bytes_needed = frame_count * sizeof(Frame);
  if (pcm_ring->available() < bytes_needed) {
    memset(frame, 0, bytes_needed);
    return frame_count;
  }
  pcm_ring->readArray((uint8_t *)frame, bytes_needed);

  float v = current_volume;
  float bal = current_balance;
  float gain = v * v * eq_preamp_gain;
  float bg = eq_bass_gain, mg = eq_mid_gain, tg = eq_treb_gain;
  static float lp_l = 0, lp_r = 0, bp_l = 0, bp_r = 0;
  int16_t max_sample = 0;
  float gain_l = (bal <= 0.5f) ? 1.0f : (1.0f - bal) * 2.0f;
  float gain_r = (bal >= 0.5f) ? 1.0f : bal * 2.0f;

  for (int i = 0; i < frame_count; i++) {
    float l = frame[i].channel1;
    float r = frame[i].channel2;

    lp_l += 0.035f * (l - lp_l);
    lp_r += 0.035f * (r - lp_r);
    bp_l += 0.35f  * (l - bp_l);
    bp_r += 0.35f  * (r - bp_r);

    float out_l = (lp_l * bg + (bp_l - lp_l) * mg + (l - bp_l) * tg) * gain * gain_l;
    float out_r = (lp_r * bg + (bp_r - lp_r) * mg + (r - bp_r) * tg) * gain * gain_r;

    int16_t sl = (int16_t)constrain((int32_t)out_l, -32767, 32767);
    int16_t sr = (int16_t)constrain((int32_t)out_r, -32767, 32767);
    frame[i].channel1 = sl;
    frame[i].channel2 = sr;

    int16_t a = abs(sl);
    if (a > max_sample) max_sample = a;
  }
  live_peak = max_sample;

  return frame_count;
}

class RingPrint : public Print {
public:
  size_t write(uint8_t b) override {
    if (!pcm_ring || pcm_ring->availableForWrite() < 1) return 0;
    pcm_ring->write(b);
    return 1;
  }
  size_t write(const uint8_t *buf, size_t size) override {
    if (!pcm_ring) return 0;
    size_t space = pcm_ring->availableForWrite();
    size_t to_write = (size < space) ? size : space;
    if (to_write > 0) pcm_ring->writeArray(buf, to_write);
    return to_write;
  }
};
RingPrint ring_out;

String clean_filename(const char *full_path) {
  if (!full_path || full_path[0] == '\0') return "Unknown";
  String name(full_path);
  int last_slash = name.lastIndexOf('/');
  if (last_slash >= 0) name = name.substring(last_slash + 1);
  if (name.endsWith(".mp3") || name.endsWith(".MP3")) name.remove(name.length() - 4);
  return name;
}

int pick_next_track(bool auto_advance) {
  if (track_count <= 1) return 0;
  if (shuffle_on) {
    int next_idx = current_track_idx;
    while (next_idx == current_track_idx) {
      next_idx = random(0, track_count);
    }
    return next_idx;
  }
  if (current_track_idx + 1 >= track_count) {
    if (auto_advance && !repeat_on) return -1;
    return 0;
  }
  return current_track_idx + 1;
}

volatile bool ui_track_dirty = false;

void sync_track_ui() {
  if (!ui_track_dirty) return;
  ui_track_dirty = false;

  if (slider_pos) lv_slider_set_value(slider_pos, 0, LV_ANIM_OFF);

  if (lbl_title && current_track_idx >= 0 && current_track_idx < track_count) {
    char title_buf[128];
    snprintf(title_buf, sizeof(title_buf), "%d. %s   ***   ",
             current_track_idx + 1, playlist[current_track_idx].display.c_str());
    lv_label_set_text(lbl_title, title_buf);
  }

  if (playlist_list) {
    uint32_t child_cnt = lv_obj_get_child_cnt(playlist_list);
    for (uint32_t i = 0; i < child_cnt; i++) {
      lv_obj_t *row = lv_obj_get_child(playlist_list, i);
      bool active = ((int)i == current_track_idx);
      lv_obj_set_style_text_color(row, active ? lv_color_hex(0xFFFFFF) : lv_color_hex(0x00FF00), 0);
    }
  }
}

volatile int req_track_idx = -1;
volatile int32_t req_seek_byte = -1;
volatile uint32_t shared_bytes_rem = 0;

void select_track_unlocked(int idx) {
  if (track_count <= 0) return;
  if (idx < 0) idx = track_count - 1;
  if (idx >= track_count) idx = 0;

  bool was_playing = is_playing;
  is_playing = false;
  delay(5);

  current_track_idx = idx;
  if (pcm_ring) pcm_ring->reset();
  mp3_file = source.selectStream(playlist[current_track_idx].sd_index);
  track_start_ms = millis();
  paused_elapsed_ms = 0;

  track_total_bytes = mp3_file ? mp3_file->available() : 0;
  shared_bytes_rem = track_total_bytes;
  track_duration_sec = playlist[current_track_idx].duration_sec;
  track_audio_offset = 0;

  if (mp3_file && track_total_bytes > 10) {
    File32 *f32 = static_cast<File32 *>(mp3_file);
    uint8_t hdr[10];
    if (f32 && f32->read(hdr, 10) == 10 && hdr[0] == 'I' && hdr[1] == 'D' && hdr[2] == '3') {
      uint32_t tagSize = ((uint32_t)(hdr[6] & 0x7F) << 21) |
                         ((uint32_t)(hdr[7] & 0x7F) << 14) |
                         ((uint32_t)(hdr[8] & 0x7F) << 7)  |
                         ((uint32_t)(hdr[9] & 0x7F));
      if (10 + tagSize < track_total_bytes) track_audio_offset = 10 + tagSize;
    }
    if (f32) f32->seekSet(track_audio_offset);
    shared_bytes_rem = track_total_bytes - track_audio_offset;
  }

  is_playing = was_playing;
  ui_track_dirty = true;
}

void select_track(int idx) {
  if (track_count <= 0) return;
  if (idx < 0) idx = track_count - 1;
  if (idx >= track_count) idx = 0;
  req_track_idx = idx;
}

void audio_decode_task(void *param) {
  static uint8_t mp3_buf[256];
  for (;;) {
    int next_req = req_track_idx;
    if (next_req >= 0) {
      req_track_idx = -1;
      req_seek_byte = -1;
      select_track_unlocked(next_req);
    }

    int32_t seek_req = req_seek_byte;
    if (seek_req >= 0 && mp3_file) {
      req_seek_byte = -1;
      bool was_playing = is_playing;
      is_playing = false;
      delay(5);

      File32 *f32 = static_cast<File32 *>(mp3_file);
      if (f32 && f32->seekSet((uint32_t)seek_req)) {
	shared_bytes_rem = f32->available();
        if (pcm_ring) pcm_ring->reset();
      }
      is_playing = was_playing;
    }

    if (is_playing && pcm_ring && a2dp_source && a2dp_source->is_connected() && mp3_file && dec_stream) {
      int iterations = 0;
      while (pcm_ring->availableForWrite() >= 5120 && iterations < 20) {
        size_t n = mp3_file->readBytes(mp3_buf, sizeof(mp3_buf));
        if (n > 0) {
          dec_stream->write(mp3_buf, n);
        } else {
          int next_idx = pick_next_track(true);
          if (next_idx >= 0) {
            select_track_unlocked(next_idx);
	    if (!mp3_file) {
              is_playing = false;
            }
          } else {
            select_track_unlocked(0);
            is_playing = false;
          }
          break;
        }
        iterations++;
      }
      shared_bytes_rem = mp3_file ? mp3_file->available() : 0;
    }

    vTaskDelay(pdMS_TO_TICKS(5));
  }
}

static uint16_t rgb332_lut[256];
static bool lut_ready = false;

void init_rgb332_lut() {
  if (lut_ready) return;
  for (int i = 0; i < 256; i++) {
    uint16_t r = (i >> 5) & 0x07;
    uint16_t g = (i >> 2) & 0x07;
    uint16_t b = i & 0x03;
    r = (r << 2) | (r >> 1);
    g = (g << 3) | g;
    b = (b << 3) | (b << 1) | (b >> 1);
    uint16_t c565 = (r << 11) | (g << 5) | b;
#if LV_COLOR_16_SWAP
    c565 = __builtin_bswap16(c565);
#endif
    rgb332_lut[i] = c565;
  }
  lut_ready = true;
}

void my_disp_flush_8bit(lv_disp_drv_t *disp, const lv_area_t *area, lv_color_t *color_p) {
  if (!lut_ready) init_rgb332_lut();

  uint32_t w = (area->x2 - area->x1 + 1);
  uint32_t h = (area->y2 - area->y1 + 1);
  uint32_t len = w * h;

  tft.startWrite();
  tft.setAddrWindow(area->x1, area->y1, w, h);

  static uint16_t lineBuf[480];
  uint8_t *src = (uint8_t *)color_p;
  while (len > 0) {
    uint32_t chunk = (len > 480) ? 480 : len;
    for (uint32_t i = 0; i < chunk; i++) {
      lineBuf[i] = rgb332_lut[src[i]];
    }
    tft.pushColors(lineBuf, chunk, true);
    src += chunk;
    len -= chunk;
  }

  tft.endWrite();
  lv_disp_flush_ready(disp);
}

void my_disp_flush(lv_disp_drv_t *disp, const lv_area_t *area, lv_color_t *color_p) {
  uint32_t w = (area->x2 - area->x1 + 1);
  uint32_t h = (area->y2 - area->y1 + 1);
  tft.startWrite();
  tft.setAddrWindow(area->x1, area->y1, w, h);
  tft.pushColors((uint16_t *)&color_p->full, w * h, true);
  tft.endWrite();
  lv_disp_flush_ready(disp);
}

void my_touchpad_read(lv_indev_drv_t *indev, lv_indev_data_t *data) {
  uint16_t x, y;
  if (tft.getTouch(&x, &y)) {
    data->state = LV_INDEV_STATE_PR;
    data->point.x = x;
    data->point.y = y;
  } else {
    data->state = LV_INDEV_STATE_REL;
  }
}

void set_bottom_view(bool show_eq) {
  if (show_eq) {
    if (pl_panel) lv_obj_add_flag(pl_panel, LV_OBJ_FLAG_HIDDEN);
    if (eq_panel) lv_obj_clear_flag(eq_panel, LV_OBJ_FLAG_HIDDEN);
    if (btn_eq) lv_img_set_src(btn_eq, &wa_eq_on);
    if (btn_pl) lv_img_set_src(btn_pl, &wa_pl_off);
  } else {
    if (eq_panel) lv_obj_add_flag(eq_panel, LV_OBJ_FLAG_HIDDEN);
    if (pl_panel) lv_obj_clear_flag(pl_panel, LV_OBJ_FLAG_HIDDEN);
    if (btn_eq) lv_img_set_src(btn_eq, &wa_eq_off);
    if (btn_pl) lv_img_set_src(btn_pl, &wa_pl_on);
  }
  lv_obj_invalidate(lv_scr_act());
}

void recalc_eq_gains() {
  float b = (eq_bands[0] + eq_bands[1] + eq_bands[2]) / 300.0f;
  float m = (eq_bands[3] + eq_bands[4] + eq_bands[5] + eq_bands[6]) / 400.0f;
  float t = (eq_bands[7] + eq_bands[8] + eq_bands[9]) / 300.0f;
  eq_bass_gain = 0.25f + b * 1.75f;
  eq_mid_gain  = 0.25f + m * 1.75f;
  eq_treb_gain = 0.25f + t * 1.75f;
}

void set_slider_color(lv_obj_t *s, int val) {
  lv_color_t c = (val <= 50) ? lv_color_mix(lv_color_hex(0xFFFF00), lv_color_hex(0x00FF00), (val * 255) / 50)
                             : lv_color_mix(lv_color_hex(0xFF0000), lv_color_hex(0xFFFF00), ((val - 50) * 255) / 50);
  lv_obj_set_style_bg_color(s, c, LV_PART_MAIN);
  lv_obj_set_style_bg_color(s, c, LV_PART_INDICATOR);
}

void build_winamp_ui() {
  lv_obj_t *scr = lv_scr_act();
  lv_obj_set_style_bg_color(scr, lv_color_hex(0x000000), 0);

  const int deck_x = (SCREEN_W == 320) ? (SCREEN_W - 275) / 2 : 4;
  const int deck_y = (SCREEN_W == 320) ? 2 : 4;

  // 1. MAIN.BMP (275x116)
  lv_obj_t *deck = lv_img_create(scr);
  lv_img_set_src(deck, &wa_main_bg);
  lv_obj_set_pos(deck, deck_x, deck_y);
  lv_obj_clear_flag(deck, LV_OBJ_FLAG_SCROLLABLE);

  // 2. TITLEBAR.BMP (275x14) + Battery % readout
  lv_obj_t *tbar = lv_img_create(deck);
  lv_img_set_src(tbar, &wa_titlebar);
  lv_obj_set_pos(tbar, 0, 0);

  // 3. Green LCD Timer ("00:00")
  lbl_time_min = lv_label_create(deck);
  lv_label_set_text(lbl_time_min, "00");
  lv_obj_set_style_text_font(lbl_time_min, &lv_font_montserrat_16, 0);
  lv_obj_set_style_text_color(lbl_time_min, lv_color_hex(0x00FF00), 0);
  lv_obj_set_width(lbl_time_min, 30);
  lv_obj_set_style_text_align(lbl_time_min, LV_TEXT_ALIGN_RIGHT, 0);
  lv_obj_set_pos(lbl_time_min, 41, 24);

  lbl_time_sec = lv_label_create(deck);
  lv_label_set_text(lbl_time_sec, "00");
  lv_obj_set_style_text_font(lbl_time_sec, &lv_font_montserrat_16, 0);
  lv_obj_set_style_text_color(lbl_time_sec, lv_color_hex(0x00FF00), 0);
  lv_obj_set_pos(lbl_time_sec, 76, 24);

  auto toggle_time_cb = [](lv_event_t *e) {
    show_remaining_time = !show_remaining_time;
  };

  lv_obj_add_flag(lbl_time_min, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_set_ext_click_area(lbl_time_min, 6);
  lv_obj_add_event_cb(lbl_time_min, toggle_time_cb, LV_EVENT_CLICKED, NULL);

  lv_obj_add_flag(lbl_time_sec, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_set_ext_click_area(lbl_time_sec, 6);
  lv_obj_add_event_cb(lbl_time_sec, toggle_time_cb, LV_EVENT_CLICKED, NULL);


  // 4. Single-Canvas 16-Bar Spectrum Analyzer at (24, 43)
  vis_canvas = lv_canvas_create(deck);
  lv_canvas_set_buffer(vis_canvas, vis_cbuf, VIS_W, VIS_H, LV_IMG_CF_INDEXED_2BIT);
  lv_canvas_set_palette(vis_canvas, 0, lv_color_hex(0x000000));
  lv_canvas_set_palette(vis_canvas, 1, lv_color_hex(0x00FF00));
  lv_canvas_set_palette(vis_canvas, 2, lv_color_hex(0xFFFF00));
  lv_canvas_set_palette(vis_canvas, 3, lv_color_hex(0xFF2200));
  lv_canvas_fill_bg(vis_canvas, lv_color_make(0, 0, 0), LV_OPA_COVER);
  lv_obj_set_pos(vis_canvas, 24, 43);

  // 5. Scrolling Track Marquee + kbps / kHz / BT status
  lbl_title = lv_label_create(deck);
  lv_label_set_long_mode(lbl_title, LV_LABEL_LONG_SCROLL_CIRCULAR);
  lv_obj_set_width(lbl_title, 152);
  lv_label_set_text(lbl_title, "WINAMP ESP32");
  lv_obj_set_style_text_font(lbl_title, &lv_font_montserrat_10, 0);
  lv_obj_set_style_text_color(lbl_title, lv_color_hex(0x00FF00), 0);
  lv_obj_set_pos(lbl_title, 112, 24);

  lbl_kbps = lv_label_create(deck);
  lv_label_set_text(lbl_kbps, "---");
  lv_obj_set_style_text_font(lbl_kbps, &lv_font_montserrat_8, 0);
  lv_obj_set_style_text_color(lbl_kbps, lv_color_hex(0x00FF00), 0);
  lv_obj_set_pos(lbl_kbps, 111, 40);

  lbl_khz = lv_label_create(deck);
  lv_label_set_text(lbl_khz, "--");
  lv_obj_set_style_text_font(lbl_khz, &lv_font_montserrat_8, 0);
  lv_obj_set_style_text_color(lbl_khz, lv_color_hex(0x00FF00), 0);
  lv_obj_set_pos(lbl_khz, 155, 40);

  lbl_bt = lv_label_create(deck);
  lv_label_set_text(lbl_bt, "*");
  lv_obj_set_style_text_font(lbl_bt, &lv_font_montserrat_16, 0);
  lv_obj_set_style_text_color(lbl_bt, lv_color_hex(0xFF0000), 0);
  lv_obj_set_pos(lbl_bt, 33, 23);

  lbl_bat = lv_label_create(deck);
  lv_label_set_text(lbl_bat, "||||}");
  lv_obj_set_style_text_font(lbl_bat, &lv_font_montserrat_8, 0);
  lv_obj_set_style_text_color(lbl_bat, lv_color_hex(0x00FF00), 0);
  lv_obj_set_pos(lbl_bat, 16, 24);

  // 6. Volume at (107, 60) & Balance (180, 60)
  slider_vol = lv_slider_create(deck);
  lv_obj_set_size(slider_vol, 60, 4);
  lv_obj_set_pos(slider_vol, 110, 60);
  lv_slider_set_range(slider_vol, 0, 100);
  lv_slider_set_value(slider_vol, 50, LV_ANIM_OFF);
  lv_obj_set_style_bg_opa(slider_vol, LV_OPA_COVER, LV_PART_MAIN);
  set_slider_color(slider_vol, 50);
  lv_obj_set_style_bg_img_src(slider_vol, &wa_vol_knob, LV_PART_KNOB);
  lv_obj_set_style_bg_opa(slider_vol, LV_OPA_TRANSP, LV_PART_KNOB);
  lv_obj_set_ext_click_area(slider_vol, 6);
  lv_obj_add_event_cb(slider_vol, [](lv_event_t *e) {
    int slider_value = lv_slider_get_value(slider_vol);
    set_slider_color(slider_vol, slider_value);
    current_volume = slider_value / 100.0f;
  }, LV_EVENT_VALUE_CHANGED, NULL);

  slider_bal = lv_slider_create(deck);
  lv_obj_set_size(slider_bal, 30, 4);
  lv_obj_set_pos(slider_bal, 180, 60);
  lv_slider_set_range(slider_bal, 0, 100);
  lv_slider_set_value(slider_bal, 50, LV_ANIM_OFF);
  lv_obj_set_style_bg_opa(slider_bal, LV_OPA_COVER, LV_PART_MAIN);
  set_slider_color(slider_bal, 50);
  lv_obj_set_style_bg_img_src(slider_bal, &wa_vol_knob, LV_PART_KNOB);
  lv_obj_set_style_bg_opa(slider_bal, LV_OPA_TRANSP, LV_PART_KNOB);
  lv_obj_set_ext_click_area(slider_bal, 6);
  lv_obj_add_event_cb(slider_bal, [](lv_event_t *e) {
    int slider_value = lv_slider_get_value(slider_bal);
    current_balance = slider_value / 100.0f;
    set_slider_color(slider_bal, slider_value);
  }, LV_EVENT_VALUE_CHANGED, NULL);

  // 7. Position Seek Bar at (16, 72)
  slider_pos = lv_slider_create(deck);
  lv_obj_set_size(slider_pos, 248, 10);
  lv_obj_set_pos(slider_pos, 16, 72);
  lv_slider_set_range(slider_pos, 0, 1000);
  lv_slider_set_value(slider_pos, 0, LV_ANIM_OFF);
  lv_obj_set_style_bg_opa(slider_pos, LV_OPA_TRANSP, LV_PART_MAIN);
  lv_obj_set_style_bg_opa(slider_pos, LV_OPA_TRANSP, LV_PART_INDICATOR);
  lv_obj_set_style_bg_img_src(slider_pos, &wa_pos_knob, LV_PART_KNOB);
  lv_obj_set_style_bg_opa(slider_pos, LV_OPA_TRANSP, LV_PART_KNOB);
  lv_obj_set_style_pad_all(slider_pos, 0, LV_PART_KNOB);
  lv_obj_set_ext_click_area(slider_pos, 6);

  lv_obj_add_event_cb(slider_pos, [](lv_event_t *e) {
    user_seeking = true;
  }, LV_EVENT_PRESSED, NULL);

  lv_obj_add_event_cb(slider_pos, [](lv_event_t *e) {
    user_seeking = false;
    if (track_total_bytes <= track_audio_offset) return;

    int permille = lv_slider_get_value(slider_pos);
    uint32_t audio_len = track_total_bytes - track_audio_offset;
    uint32_t target_byte = track_audio_offset + (((uint64_t)audio_len * permille) / 1000);
    target_byte &= ~0x1FFUL;
    if (target_byte < track_audio_offset) target_byte = track_audio_offset;

    if (track_duration_sec > 0) {
      uint32_t new_sec = ((uint32_t)track_duration_sec * permille) / 1000;
      track_start_ms = millis() - (new_sec * 1000UL);
      paused_elapsed_ms = new_sec * 1000UL;
    }
    req_seek_byte = (int32_t)target_byte;
  }, LV_EVENT_RELEASED, NULL);

  // 8. Transport Buttons: |< |> || [] >|
  const lv_img_dsc_t *up_imgs[] = {&wa_prev_up, &wa_play_up, &wa_pause_up, &wa_stop_up, &wa_next_up};
  const lv_img_dsc_t *dn_imgs[] = {&wa_prev_dn, &wa_play_dn, &wa_pause_dn, &wa_stop_dn, &wa_next_dn};

  for (int i = 0; i < 5; i++) {
    lv_obj_t *btn = lv_imgbtn_create(deck);
    lv_imgbtn_set_src(btn, LV_IMGBTN_STATE_RELEASED, NULL, up_imgs[i], NULL);
    lv_imgbtn_set_src(btn, LV_IMGBTN_STATE_PRESSED, NULL, dn_imgs[i], NULL);
    lv_obj_set_size(btn, 23, 18);
    lv_obj_set_pos(btn, 16 + i * 23, 88);
    lv_obj_set_ext_click_area(btn, 4);

    lv_obj_add_event_cb(btn, [](lv_event_t *e) {
      int idx = (int)(intptr_t)lv_event_get_user_data(e);
      if (idx == 0) select_track(current_track_idx - 1);
      if (idx == 1) { if (!is_playing) { track_start_ms = millis() - paused_elapsed_ms; is_playing = true; } }
      if (idx == 2) { if (is_playing) { paused_elapsed_ms = millis() - track_start_ms; is_playing = false; } }
      if (idx == 3) { select_track(current_track_idx); is_playing = false; paused_elapsed_ms = 0; }
      if (idx == 4) { int n = pick_next_track(false); if (n >= 0) select_track(n); }
    }, LV_EVENT_CLICKED, (void *)(intptr_t)i);
  }

  // 9. Shuffle & Repeat Toggle Buttons
  btn_shuf = lv_img_create(deck);
  lv_img_set_src(btn_shuf, shuffle_on ? &wa_shuf_on : &wa_shuf_off);
  lv_obj_set_pos(btn_shuf, 164, 89);
  lv_obj_add_flag(btn_shuf, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_set_ext_click_area(btn_shuf, 4);
  lv_obj_add_event_cb(btn_shuf, [](lv_event_t *e) {
    shuffle_on = !shuffle_on;
    lv_img_set_src(btn_shuf, shuffle_on ? &wa_shuf_on : &wa_shuf_off);
  }, LV_EVENT_CLICKED, NULL);

  btn_rep = lv_img_create(deck);
  lv_img_set_src(btn_rep, repeat_on ? &wa_rep_on : &wa_rep_off);
  lv_obj_set_pos(btn_rep, 211, 89);
  lv_obj_add_flag(btn_rep, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_set_ext_click_area(btn_rep, 4);
  lv_obj_add_event_cb(btn_rep, [](lv_event_t *e) {
    repeat_on = !repeat_on;
    lv_img_set_src(btn_rep, repeat_on ? &wa_rep_on : &wa_rep_off);
  }, LV_EVENT_CLICKED, NULL);


  // 9b. EQ (23x12 at 219, 58) & PL (23x12 at 242, 58) Toggle Buttons
  btn_eq = lv_img_create(deck);
  lv_img_set_src(btn_eq, &wa_eq_off);
  lv_obj_set_pos(btn_eq, 219, 56);
  lv_obj_add_flag(btn_eq, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_set_ext_click_area(btn_eq, 4);
  lv_obj_add_event_cb(btn_eq, [](lv_event_t *e) {
    set_bottom_view(true);
  }, LV_EVENT_CLICKED, NULL);

  btn_pl = lv_img_create(deck);
  lv_img_set_src(btn_pl, &wa_pl_on);
  lv_obj_set_pos(btn_pl, 242, 56);
  lv_obj_add_flag(btn_pl, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_set_ext_click_area(btn_pl, 4);
  lv_obj_add_event_cb(btn_pl, [](lv_event_t *e) {
    set_bottom_view(false);
  }, LV_EVENT_CLICKED, NULL);

  // 10. Shared Lower Panel (Same bounds for both Playlist & Equalizer)
  int panel_x = 22;
  int panel_y = (SCREEN_W == 320) ? 121 : 124;
  int panel_w = SCREEN_W - 45;
  int panel_h = SCREEN_H - panel_y - 4;

  int pl_h = (SCREEN_H > 240) ? (SCREEN_H - panel_y - 4) : 116;
  int bot_y = pl_h - 5;
  int inner_h = bot_y - 20;

  // --- View A: Winamp Playlist Frame (Header + Side/Bottom Borders + List + Scroller) ---
  pl_panel = lv_obj_create(scr);
  lv_obj_set_size(pl_panel, 275, pl_h);
  lv_obj_set_pos(pl_panel, deck_x, panel_y);
  lv_obj_set_style_radius(pl_panel, 0, 0);
  lv_obj_set_style_bg_color(pl_panel, lv_color_hex(0x000000), 0);
  lv_obj_set_style_border_width(pl_panel, 0, 0);
  lv_obj_set_style_pad_all(pl_panel, 0, 0);
  lv_obj_clear_flag(pl_panel, LV_OBJ_FLAG_SCROLLABLE);

  auto add_spr = [](lv_obj_t *p, const lv_img_dsc_t *src, int x, int y) {
    lv_obj_t *im = lv_img_create(p);
    lv_img_set_src(im, src);
    lv_obj_set_pos(im, x, y);
    return im;
  };

  add_spr(pl_panel, &wa_pl_top_left,  0,   0);
  add_spr(pl_panel, &wa_pl_top_fill,  25,  0);
  add_spr(pl_panel, &wa_pl_top_fill,  50,  0);
  add_spr(pl_panel, &wa_pl_top_fill,  62,  0);
  add_spr(pl_panel, &wa_pl_title,     87,  0);
  add_spr(pl_panel, &wa_pl_top_fill,  187, 0);
  add_spr(pl_panel, &wa_pl_top_fill,  212, 0);
  add_spr(pl_panel, &wa_pl_top_fill,  225, 0);
  add_spr(pl_panel, &wa_pl_top_right, 250, 0);

  for (int y = 20; y < bot_y; y += 29) {
    int tile_y = (y + 29 > bot_y) ? (bot_y - 29) : y; // Overlap last tile cleanly at bot_y
    add_spr(pl_panel, &wa_pl_left_edge,  0,   tile_y);
    add_spr(pl_panel, &wa_pl_right_edge, 255, tile_y);
  }

  // Bottom 5px border flush at bot_y
  add_spr(pl_panel, &wa_pl_bot_left,  0,   bot_y);
  add_spr(pl_panel, &wa_pl_bot_right, 125, bot_y);

  // Inner scrollable track list
  playlist_list = lv_list_create(pl_panel);
  lv_obj_set_size(playlist_list, 243, inner_h);
  lv_obj_set_pos(playlist_list, 12, 20);
  lv_obj_set_style_radius(playlist_list, 0, 0);
  lv_obj_set_style_bg_color(playlist_list, lv_color_hex(0x000000), 0);
  lv_obj_set_style_border_width(playlist_list, 0, 0);
  lv_obj_set_style_pad_all(playlist_list, 2, 0);
  lv_obj_set_scrollbar_mode(playlist_list, LV_SCROLLBAR_MODE_OFF);

  // Scrollbar thumb with dynamic travel range (y = 21 down to bot_y - 19)
  static lv_obj_t *pl_scroll_thumb = nullptr;
  static int pl_scroll_max_y = 92;
  pl_scroll_max_y = bot_y - 19;
  pl_scroll_thumb = add_spr(pl_panel, &wa_pl_scroll_knob, 260, 21);

  lv_obj_add_event_cb(playlist_list, [](lv_event_t *e) {
    if (!pl_scroll_thumb) return;
    lv_coord_t top = lv_obj_get_scroll_top(playlist_list);
    lv_coord_t bottom = lv_obj_get_scroll_bottom(playlist_list);
    lv_coord_t total = top + bottom;
    int travel = pl_scroll_max_y - 21;
    int y = (total > 0 && travel > 0) ? (21 + (top * travel) / total) : 21;
    lv_obj_set_pos(pl_scroll_thumb, 260, constrain(y, 21, pl_scroll_max_y));
  }, LV_EVENT_SCROLL, NULL);

  // --- View B: Winamp Equalizer (275x116) ---
  eq_panel = lv_img_create(scr);
  lv_img_set_src(eq_panel, &wa_eq_bg);
  lv_obj_set_pos(eq_panel, deck_x, panel_y);
  lv_obj_clear_flag(eq_panel, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_add_flag(eq_panel, LV_OBJ_FLAG_HIDDEN);

  // Active "WINAMP EQUALIZER" titlebar at (0, 0)
  lv_obj_t *eq_tbar = lv_img_create(eq_panel);
  lv_img_set_src(eq_tbar, &wa_eq_titlebar);
  lv_obj_set_pos(eq_tbar, 0, 0);

  // Mini EQ curve in top-center graph box (x = 86, y = 17, w = 113, h = 19)
  eq_curve_line = lv_line_create(eq_panel);
  lv_obj_set_pos(eq_curve_line, 85, 17);
  lv_obj_set_size(eq_curve_line, 120, 19);
  lv_obj_set_style_line_width(eq_curve_line, 1, 0);
  lv_obj_set_style_line_color(eq_curve_line, lv_color_hex(0xFFAA00), 0);
  lv_obj_set_style_line_rounded(eq_curve_line, false, 0);
  update_eq_curve();

  // "FLAT" reset button in the PRESETS slot at (217, 18)
  lv_obj_t *btn_flat = lv_btn_create(eq_panel);
  lv_obj_set_size(btn_flat, 44, 10);
  lv_obj_set_style_radius(btn_flat, 0, 0);
  lv_obj_set_pos(btn_flat, 217, 18);
  lv_obj_set_style_bg_color(btn_flat, lv_color_hex(0xBBCCDD), 0);
  lv_obj_set_style_text_color(btn_flat, lv_color_hex(0x000000), 0);
  lv_obj_t *lbl_flat = lv_label_create(btn_flat);
  lv_label_set_text(lbl_flat, "FLAT");
  lv_obj_set_style_text_font(lbl_flat, &lv_font_montserrat_8, 0);
  lv_obj_center(lbl_flat);

  // 10 vertical EQ sliders aligned to EQMAIN.BMP grooves (X = 78 + b*18, Y = 38, H = 62)
  for (int b = 0; b < 10; b++) {
    int sx = 83 + b * 18;
    lv_obj_t *s = lv_slider_create(eq_panel);
    lv_obj_set_size(s, 5, 60);
    lv_obj_set_pos(s, sx, 39);
    lv_slider_set_range(s, 0, 100);
    lv_slider_set_value(s, eq_bands[b], LV_ANIM_OFF);
    lv_obj_set_style_bg_opa(s, LV_OPA_COVER, LV_PART_MAIN);
    set_slider_color(s, 50);
    lv_obj_set_style_bg_img_src(s, &wa_eq_knob, LV_PART_KNOB);
    lv_obj_set_style_bg_opa(s, LV_OPA_TRANSP, LV_PART_KNOB);
    lv_obj_set_ext_click_area(s, 6);

    lv_obj_add_event_cb(s, [](lv_event_t *e) {
      int band = (int)(intptr_t)lv_event_get_user_data(e);
      lv_obj_t *target = (lv_obj_t *)lv_event_get_target(e);
      eq_bands[band] = lv_slider_get_value(target);
      set_slider_color(target, eq_bands[band]);
      recalc_eq_gains();
      update_eq_curve();
    }, LV_EVENT_VALUE_CHANGED, (void *)(intptr_t)b);
  }


  // Preamp slider aligned to the far-left PREAMP groove (X = 23, Y = 38, H = 62)
  slider_preamp = lv_slider_create(eq_panel);
  lv_obj_set_size(slider_preamp, 5, 60);
  lv_obj_set_pos(slider_preamp, 26, 39);
  lv_slider_set_range(slider_preamp, 0, 100);
  lv_slider_set_value(slider_preamp, 50, LV_ANIM_OFF);
  lv_obj_set_style_bg_opa(slider_preamp, LV_OPA_COVER, LV_PART_MAIN);
  set_slider_color(slider_preamp, 50);
  lv_obj_set_style_bg_img_src(slider_preamp, &wa_eq_knob, LV_PART_KNOB);
  lv_obj_set_style_bg_opa(slider_preamp, LV_OPA_TRANSP, LV_PART_KNOB);
  lv_obj_set_ext_click_area(slider_preamp, 6);

  lv_obj_add_event_cb(btn_flat, [](lv_event_t *e) {
    for (int b = 0; b < 11; b++) {
      if (b < 10) {
        eq_bands[b] = 50;
      }
      lv_obj_t *sl = lv_obj_get_child(eq_panel, 3 + b);
      if (sl) {
        lv_slider_set_value(sl, 50, LV_ANIM_OFF);
        set_slider_color(sl, 50);
      }
    }
    eq_preamp_gain = 1.0f;
    recalc_eq_gains();
    update_eq_curve();
  }, LV_EVENT_CLICKED, NULL);

  lv_obj_add_event_cb(slider_preamp, [](lv_event_t *e) {
    int val = lv_slider_get_value(slider_preamp);
    eq_preamp_gain = (val <= 50)
      ? (0.25f + (val / 50.0f) * 0.75f)
      : (1.0f + ((val - 50) / 50.0f) * 1.0f);
    set_slider_color(slider_preamp, val);
    update_eq_curve();
  }, LV_EVENT_VALUE_CHANGED, NULL);

}

void populate_playlist() {
  playlist.clear();
  int raw_count = source.size();
  for (int i = 0; i < raw_count; i++) {
    Stream *st = source.selectStream(i);
    const char *path = source.toStr();
    if (!path || strlen(path) == 0) break;
    playlist.push_back({ i, clean_filename(path), get_mp3_duration_sec(st) });
  }

  std::sort(playlist.begin(), playlist.end(), [](const TrackItem &a, const TrackItem &b) {
    return strcasecmp(a.display.c_str(), b.display.c_str()) < 0;
  });

  track_count = playlist.size();
  for (int i = 0; i < track_count; i++) {
    char titleBuf[80];
    snprintf(titleBuf, sizeof(titleBuf), "%d. %s", i + 1, playlist[i].display.c_str());

    lv_obj_t *btn = lv_list_add_btn(playlist_list, NULL, titleBuf);
    lv_obj_set_style_bg_color(btn, lv_color_hex(0x000000), 0);
    lv_obj_set_style_text_color(btn, lv_color_hex(0x00FF00), 0);
    lv_obj_set_style_text_font(btn, &lv_font_montserrat_10, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_set_style_pad_ver(btn, 2, 0);
    lv_obj_set_style_pad_hor(btn, 4, 0);
    lv_obj_set_style_pad_column(btn, 4, 0);

    lv_obj_t *lbl_name = lv_obj_get_child(btn, 0);
    if (lbl_name) {
      lv_label_set_long_mode(lbl_name, LV_LABEL_LONG_CLIP);
      lv_obj_set_flex_grow(lbl_name, 1);
    }

    uint16_t sec = playlist[i].duration_sec;
    if (sec > 0) {
      char timeBuf[12];
      snprintf(timeBuf, sizeof(timeBuf), "%u:%02u", sec / 60, sec % 60);
      lv_obj_t *lbl_dur = lv_label_create(btn);
      lv_label_set_text(lbl_dur, timeBuf);
      lv_obj_set_width(lbl_dur, LV_SIZE_CONTENT);
    }

    lv_obj_add_event_cb(btn, [](lv_event_t *e) {
      select_track((int)(intptr_t)lv_event_get_user_data(e));
    }, LV_EVENT_CLICKED, (void *)(intptr_t)i);
  }
}

// Bluetooth A2DP latency compensation for spectrum analyzer (~150-200 ms typical SBC lag)
constexpr int PEAK_DELAY_SLOTS = 16;
static int16_t peak_history[PEAK_DELAY_SLOTS] = {0};
static uint8_t peak_write_idx = 0;

// Set how many 50 ms ticks to delay the visual spectrum (e.g., 3 = 150 ms, 4 = 200 ms)
volatile uint8_t bt_vis_delay_ticks = 4;

void update_spectrum_canvas() {
  if (!pcm_ring || (is_playing && pcm_ring->available() < 1024)) return;

  int16_t current_p = is_playing ? live_peak : 0;
  peak_history[peak_write_idx] = current_p;

  uint8_t delay_slots = constrain(bt_vis_delay_ticks, 0, PEAK_DELAY_SLOTS - 1);
  uint8_t read_idx = (peak_write_idx + PEAK_DELAY_SLOTS - delay_slots) % PEAK_DELAY_SLOTS;
  peak_write_idx = (peak_write_idx + 1) % PEAK_DELAY_SLOTS;

  int peak = peak_history[read_idx];
  int level = map(constrain(peak, 0, 26000), 0, 26000, 1, 15);

  memset(vis_cbuf + 16, 0, sizeof(vis_cbuf) - 16);
  lv_color_t c_green = {.full = 1};
  lv_color_t c_yellow = {.full = 2};
  lv_color_t c_red = {.full = 3};
  for (int i = 0; i < 16; i++) {
    int target = (is_playing && peak > 200) ? constrain(level - abs(i - 6) + random(-2, 4), 1, 15) : 1;
    if (target > vis_heights[i]) vis_heights[i] = target;
    else if (vis_heights[i] > 1) vis_heights[i]--;
    int h = vis_heights[i];
    int x0 = i * 5;
    for (int y = 0; y < h; y++) {
      int py = (VIS_H - 1) - y;
      lv_color_t col = (y > 11) ? c_red : ((y > 7) ? c_yellow : c_green);
      for (int dx = 0; dx < 3; dx++) {
	if (py >= 0 && py < VIS_H && (x0 + dx) < VIS_W) {
          lv_canvas_set_px_color(vis_canvas, x0 + dx, py, col);
        }
      }
    }
  }
  lv_obj_invalidate(vis_canvas);
}

static File32 bmpFile;
static uint16_t snapW = 0, snapH = 0;

void bmp_flush_cb(lv_disp_drv_t *disp, const lv_area_t *area, lv_color_t *color_p) {
  uint32_t w = area->x2 - area->x1 + 1;
  uint32_t h = area->y2 - area->y1 + 1;

  for (uint32_t row = 0; row < h; row++) {
    uint32_t y = area->y1 + row;
    uint32_t fileOffset = 66 + ((snapH - 1 - y) * snapW + area->x1) * 2;
    bmpFile.seekSet(fileOffset);

#if LV_COLOR_16_SWAP
    static uint16_t rowBuf[480];
    uint16_t *src = ((uint16_t *)color_p) + row * w;
    for (uint32_t i = 0; i < w; i++) {
      rowBuf[i] = __builtin_bswap16(src[i]);
    }
    bmpFile.write((uint8_t *)rowBuf, w * 2);
#else
    bmpFile.write((uint8_t *)(((uint16_t *)color_p) + row * w), w * 2);
#endif
  }
  lv_disp_flush_ready(disp);
}

bool save_screenshot_bmp(const char *path) {
  auto &sd = source.getAudioFs();
  if (!sd.vol()) return false;

  bool was_playing = is_playing;
  is_playing = false;
  delay(15);

  lv_disp_t *disp = lv_disp_get_default();
  snapW = lv_disp_get_hor_res(disp);
  snapH = lv_disp_get_ver_res(disp);
  uint32_t imgSize = snapW * snapH * 2;
  uint32_t fileSize = 66 + imgSize;

  bmpFile = sd.open(path, O_RDWR | O_CREAT | O_TRUNC);
  if (!bmpFile) {
    is_playing = was_playing;
    return false;
  }

  uint8_t hdr[66] = {
    'B','M',
    (uint8_t)(fileSize), (uint8_t)(fileSize >> 8), (uint8_t)(fileSize >> 16), (uint8_t)(fileSize >> 24),
    0,0, 0,0,
    66,0,0,0,
    40,0,0,0,
    (uint8_t)(snapW), (uint8_t)(snapW >> 8), 0,0,
    (uint8_t)(snapH), (uint8_t)(snapH >> 8), 0,0,
    1,0,
    16,0,
    3,0,0,0,
    (uint8_t)(imgSize), (uint8_t)(imgSize >> 8), (uint8_t)(imgSize >> 16), (uint8_t)(imgSize >> 24),
    0x13,0x0B,0,0, 0x13,0x0B,0,0, 0,0,0,0, 0,0,0,0,
    0x00,0xF8,0x00,0x00,
    0xE0,0x07,0x00,0x00,
    0x1F,0x00,0x00,0x00
  };
  bmpFile.write(hdr, 66);

  static uint8_t zeroBuf[512] = {0};
  uint32_t remaining = imgSize;
  while (remaining > 0) {
    uint32_t chunk = (remaining > sizeof(zeroBuf)) ? sizeof(zeroBuf) : remaining;
    bmpFile.write(zeroBuf, chunk);
    remaining -= chunk;
  }
  bmpFile.flush();

  auto orig_flush = disp->driver->flush_cb;
  disp->driver->flush_cb = bmp_flush_cb;

  lv_obj_invalidate(lv_scr_act());
  lv_refr_now(disp);

  disp->driver->flush_cb = orig_flush;
  bmpFile.close();

  is_playing = was_playing;
  return true;
}

bool save_next_screenshot_bmp() {
  auto &sd = source.getAudioFs();
  if (!sd.vol()) return false;

  static int next_idx = 1;
  char path[16];
  while (next_idx <= 999) {
    snprintf(path, sizeof(path), "/CAP%03d.BMP", next_idx++);
    if (!sd.exists(path)) {
#if defined(SERIAL_DEBUG)
      Serial.printf("Saving screenshot to %s...\n\r", path);
#endif
      return save_screenshot_bmp(path);
    }
  }
  return false;
}

void setup() {
#if defined(SERIAL_DEBUG)
  Serial.begin(115200);
#endif
  delay(200);
  esp_bt_controller_mem_release(ESP_BT_MODE_BLE);
#if defined(SERIAL_DEBUG)
  Serial.printf("Free heap at start: %u bytes\n\r", ESP.getFreeHeap());
#endif
  randomSeed(esp_random());
  analogReadResolution(12);
  pinMode(AUDIO_EN_PIN, OUTPUT);
  digitalWrite(AUDIO_EN_PIN, LOW);
  pinMode(TFT_BL, OUTPUT);
  digitalWrite(TFT_BL, TFT_BACKLIGHT_ON);
  sdSPI.begin(SYS_SD_CLK, SYS_SD_D0, SYS_SD_CMD, SYS_SD_CS);

  bool no_sd = false;

  delay(100);
  if (!source.begin()) {
     no_sd = true;
  }

  tft.init();
  if (TFT_WIDTH < 320) {
    tft.setRotation(1);
  }

  if (no_sd) {
    tft.fillScreen(TFT_RED);
  } else {
    tft.fillScreen(TFT_BLACK);
  }

  uint16_t calData[5] = { 300, 3600, 300, 3600, 7 };
  tft.calibrateTouch(calData, TFT_RED, TFT_BLUE, TFT_WIDTH/40);
  tft.setTouch(calData);

  if (no_sd) {
    tft.fillScreen(TFT_RED);
  } else {
    tft.fillScreen(TFT_BLACK);
  }

  lv_init();
  buf1 = (lv_color_t *)malloc(SCREEN_W * 5 * sizeof(lv_color_t));
  lv_disp_draw_buf_init(&draw_buf, buf1, NULL, SCREEN_W * 5);
  static lv_disp_drv_t disp_drv;
  lv_disp_drv_init(&disp_drv);
  disp_drv.hor_res = SCREEN_W;
  disp_drv.ver_res = SCREEN_H;
  disp_drv.flush_cb = my_disp_flush;
  disp_drv.draw_buf = &draw_buf;
  lv_disp_drv_register(&disp_drv);
  static lv_indev_drv_t indev_drv;
  lv_indev_drv_init(&indev_drv);
  indev_drv.type = LV_INDEV_TYPE_POINTER;
  indev_drv.read_cb = my_touchpad_read;
  lv_indev_drv_register(&indev_drv);
#if defined(SERIAL_DEBUG)
  Serial.printf("Free heap after lvgl init: %u bytes\n\r", ESP.getFreeHeap());
#endif

  build_winamp_ui();
  populate_playlist();
  select_track_unlocked(0);
  sync_track_ui();

#if defined(SERIAL_DEBUG)
  Serial.printf("Free heap before BT start: %u bytes\n\r", ESP.getFreeHeap());
#endif

  pcm_ring = new RingBuffer<uint8_t>(5120 * 2);
  decoder = new MP3DecoderHelix();
  dec_stream = new EncodedAudioStream(&ring_out, decoder);
  dec_stream->begin();

  xTaskCreatePinnedToCore(
    audio_decode_task,
    "AudioDecode",
    6 * 1024,
    NULL,
    2,
    NULL,
    1
  );

  a2dp_source = new BluetoothA2DPSource();
  a2dp_source->set_auto_reconnect(false);
  a2dp_source->set_data_callback_in_frames(get_bt_audio_data);
  speaker_name[0] = '\0';
  if (get_bt_name(speaker_name, sizeof(speaker_name)) && speaker_name[0] != '\0') {
#if defined(SERIAL_DEBUG)
    Serial.printf("Connecting to %s...\n\r", speaker_name);
#endif
    a2dp_source->start(speaker_name);
  }

#if defined(SERIAL_DEBUG)
  Serial.printf("Free heap after BT start: %u bytes\n\r", ESP.getFreeHeap());
#endif
}

void loop() {
  static bool first_run = false;
  static uint32_t last_lvgl = millis();
  uint32_t now = millis();
  uint32_t elapsed = now - last_lvgl;
  if (elapsed >= 15) {
    last_lvgl = now;
    sync_track_ui();
    lv_tick_inc(elapsed);
    lv_timer_handler();
  }

  static uint32_t last_vis = 0;
  if (now - last_vis >= 50) {
    last_vis = now;
    update_spectrum_canvas();
  }

  static uint32_t last_ui = 0;
  if (now - last_ui >= 600) {
    last_ui = now;
    bool bt_ok = (a2dp_source && a2dp_source->is_connected());
    lv_obj_set_style_text_color(lbl_bt, bt_ok ? lv_color_hex(0x0000FF) : lv_color_hex(0xFF0000), 0);

    static bool was_bt_connected = false;
    static bool auto_play_on_connect = false;
    static uint32_t last_bt_scan_ms = 0;


    if (bt_ok) {
      if (!was_bt_connected) {
        was_bt_connected = true;
#if defined(SERIAL_DEBUG)
        auto info = a2dp_source->get_audio_info();
        Serial.printf("BT negotiated: %d Hz, %d ch\n\r", info.sample_rate, info.channels);
#endif
        if (auto_play_on_connect && !is_playing) {
          track_start_ms = now - paused_elapsed_ms;
          is_playing = true;
        }
      }
      last_bt_scan_ms = now;
    } else {
      if (was_bt_connected) {
        auto_play_on_connect = is_playing;
        if (is_playing) {
          paused_elapsed_ms = now - track_start_ms;
          is_playing = false;
        }
        was_bt_connected = false;
      }

      if ((a2dp_source && speaker_name[0] != '\0') && (first_run || (now - last_bt_scan_ms >= 30000))) {
	first_run = false;
        last_bt_scan_ms = now;
#if defined(SERIAL_DEBUG)
        Serial.printf("Scanning for %s...\n\r", speaker_name);
#endif
        esp_bt_gap_start_discovery(ESP_BT_INQ_MODE_GENERAL_INQUIRY, 16, 0);
      }
    }

    uint32_t elapsed_sec = (is_playing ? (now - track_start_ms) : paused_elapsed_ms) / 1000;
    char tbuf_min[8];
    char tbuf_sec[6];

    if (show_remaining_time && track_duration_sec > 0) {
      uint32_t rem_sec = (track_duration_sec > elapsed_sec) ? (track_duration_sec - elapsed_sec) : 0;
      snprintf(tbuf_min, sizeof(tbuf_min), "-%02lu", (rem_sec / 60) % 100);
      snprintf(tbuf_sec, sizeof(tbuf_sec), "%02lu", rem_sec % 60);
    } else {
      snprintf(tbuf_min, sizeof(tbuf_min), "%02lu", (elapsed_sec / 60) % 100);
      snprintf(tbuf_sec, sizeof(tbuf_sec), "%02lu", elapsed_sec % 60);
    }

    lv_label_set_text(lbl_time_min, tbuf_min);
    lv_label_set_text(lbl_time_sec, tbuf_sec);

    static int last_kbps = -1, last_khz = -1;
    if (decoder && decoder->driver() && track_total_bytes > 0) {
      MP3FrameInfo fi = decoder->driver()->audioInfo();
      int kbps = fi.bitrate / 1000;
      int khz = fi.samprate / 1000;
      if (kbps > 0 && kbps != last_kbps) {
        last_kbps = kbps;
        char bbuf[8];
        snprintf(bbuf, sizeof(bbuf), "%d", kbps);
        lv_label_set_text(lbl_kbps, bbuf);
      }
      if (khz > 0 && khz != last_khz) {
        last_khz = khz;
        char kbuf[8];
        snprintf(kbuf, sizeof(kbuf), "%d", khz);
        lv_label_set_text(lbl_khz, kbuf);
      }
      if (track_duration_sec == 0 && fi.bitrate > 0) {
        track_duration_sec = ((track_total_bytes - track_audio_offset) * 8ULL) / fi.bitrate;
      }
      if (!user_seeking && slider_pos && track_total_bytes > track_audio_offset) {
        uint32_t audio_len = track_total_bytes - track_audio_offset;
        uint32_t rem = shared_bytes_rem;
        uint32_t played = (audio_len > rem) ? (audio_len - rem) : 0;
        int permille = (int)(((uint64_t)played * 1000ULL) / audio_len);
        lv_slider_set_value(slider_pos, constrain(permille, 0, 1000), LV_ANIM_OFF);
      }
    }

    uint32_t mv_sum = 0;
    for (int s = 0; s < 8; s++) mv_sum += analogReadMilliVolts(BAT_ADC_PIN);
    uint32_t bat_mv = (mv_sum / 8) * 2;
    int bat_pct = constrain(map((int)bat_mv, 3300, 4200, 0, 100), 0, 100);
    char bat_buf[10];
    if (bat_pct < 20) {
      snprintf(bat_buf, sizeof(bat_buf), "}    ");
      lv_obj_set_style_text_color(lbl_bat, lv_color_hex(0xFF0000), 0);
    } else if (bat_pct < 40) {
      snprintf(bat_buf, sizeof(bat_buf), "|}   ");
      lv_obj_set_style_text_color(lbl_bat, lv_color_hex(0xFF0000), 0);
    } else if (bat_pct < 60) {
      snprintf(bat_buf, sizeof(bat_buf), "||}  ");
      lv_obj_set_style_text_color(lbl_bat, lv_color_hex(0xFF3300), 0);
    } else if (bat_pct < 80) {
      snprintf(bat_buf, sizeof(bat_buf), "|||} ");
      lv_obj_set_style_text_color(lbl_bat, lv_color_hex(0xFF3300), 0);
    } else {
      snprintf(bat_buf, sizeof(bat_buf), "||||}");
      lv_obj_set_style_text_color(lbl_bat, lv_color_hex(0x00FF00), 0);
    }
    lv_label_set_text(lbl_bat, bat_buf);
#if defined(SERIAL_DEBUG)
    if (bt_ok && is_playing) {
      Serial.printf("Free heap: %u bytes\n\r", ESP.getFreeHeap());
    }
#endif
  }

  if (digitalRead(0) == LOW) {
    unsigned long pressStartTime = millis();
    bool triggeredPress = false;

    while (digitalRead(0) == LOW) {
      if (!triggeredPress && (millis() - pressStartTime >= 200)) {
        triggeredPress = true;
      }
      delay(10);
    }
    if (triggeredPress) {
      bool was_playing = is_playing;
      is_playing = false;
      delay(15);
      is_playing = was_playing;
      save_next_screenshot_bmp();
      delay(2000);
    }
  }

  delay(1);
}
