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

#define VIS_W 76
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
};
std::vector<TrackItem> playlist;

Stream *mp3_file = nullptr;
int track_count = 0;
int current_track_idx = 0;
volatile float current_volume = 0.5f;
volatile float current_balance = 0.5f;
volatile bool is_playing = false;
volatile int16_t live_peak = 0;
bool shuffle_on = false;
bool repeat_on = true;

uint32_t track_start_ms = 0;
uint32_t paused_elapsed_ms = 0;
uint32_t track_total_bytes = 0;
uint32_t track_duration_sec = 0;
bool user_seeking = false;

static lv_disp_draw_buf_t draw_buf;
static lv_color_t *buf1 = nullptr;

lv_obj_t *eq_panel, *btn_eq, *btn_pl;
bool showing_eq = false;

volatile float eq_bass_gain = 1.0f;
volatile float eq_mid_gain  = 1.0f;
volatile float eq_treb_gain = 1.0f;
int8_t eq_bands[10] = {50, 50, 50, 50, 50, 50, 50, 50, 50, 50};

lv_obj_t *lbl_title, *lbl_time_min, *lbl_time_sec, *lbl_kbps, *lbl_khz, *lbl_bt, *lbl_bat;
lv_obj_t *slider_vol, *slider_bal, *slider_pos, *playlist_list;
lv_obj_t *btn_shuf, *btn_rep, *vis_canvas;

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
  float gain = v * v;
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

void select_track(int idx) {
  if (track_count <= 0) return;
  if (idx < 0) idx = track_count - 1;
  if (idx >= track_count) idx = 0;

  current_track_idx = idx;
  if (pcm_ring) pcm_ring->reset();
  mp3_file = source.selectStream(playlist[current_track_idx].sd_index);
  track_start_ms = millis();
  paused_elapsed_ms = 0;

  track_total_bytes = mp3_file ? mp3_file->available() : 0;
  track_duration_sec = 0;
  if (slider_pos) lv_slider_set_value(slider_pos, 0, LV_ANIM_OFF);

  if (lbl_title) {
    String title = String(current_track_idx + 1) + ". " + playlist[current_track_idx].display + "   ***   ";
    lv_label_set_text(lbl_title, title.c_str());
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
  showing_eq = show_eq;
  if (showing_eq) {
    lv_obj_add_flag(playlist_list, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(eq_panel, LV_OBJ_FLAG_HIDDEN);
  } else {
    lv_obj_add_flag(eq_panel, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(playlist_list, LV_OBJ_FLAG_HIDDEN);
  }
  if (btn_eq) lv_img_set_src(btn_eq, showing_eq ? &wa_eq_on : &wa_eq_off);
  if (btn_pl) lv_img_set_src(btn_pl, !showing_eq ? &wa_pl_on : &wa_pl_off);
}

void recalc_eq_gains() {
  float b = (eq_bands[0] + eq_bands[1] + eq_bands[2]) / 300.0f;
  float m = (eq_bands[3] + eq_bands[4] + eq_bands[5] + eq_bands[6]) / 400.0f;
  float t = (eq_bands[7] + eq_bands[8] + eq_bands[9]) / 300.0f;
  eq_bass_gain = 0.25f + b * 1.75f;
  eq_mid_gain  = 0.25f + m * 1.75f;
  eq_treb_gain = 0.25f + t * 1.75f;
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
  lv_obj_set_pos(lbl_time_min, 50, 24);

  lbl_time_sec = lv_label_create(deck);
  lv_label_set_text(lbl_time_sec, "00");
  lv_obj_set_style_text_font(lbl_time_sec, &lv_font_montserrat_16, 0);
  lv_obj_set_style_text_color(lbl_time_sec, lv_color_hex(0x00FF00), 0);
  lv_obj_set_pos(lbl_time_sec, 77, 24);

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
  lv_obj_set_pos(lbl_bt, 36, 23);

  lbl_bat = lv_label_create(deck);
  lv_label_set_text(lbl_bat, "||||}");
  lv_obj_set_style_text_font(lbl_bat, &lv_font_montserrat_8, 0);
  lv_obj_set_style_text_color(lbl_bat, lv_color_hex(TFT_GREEN), 0);
  lv_obj_set_pos(lbl_bat, 20, 24);

  // 6. Volume at (107, 60) & Balance (180, 60)
  slider_vol = lv_slider_create(deck);
  lv_obj_set_size(slider_vol, 60, 5);
  lv_obj_set_pos(slider_vol, 110, 60);
  lv_obj_set_style_radius(slider_vol, 0, LV_PART_MAIN);
  lv_obj_set_style_radius(slider_vol, 0, LV_PART_INDICATOR);
  lv_slider_set_range(slider_vol, 0, 100);
  lv_slider_set_value(slider_vol, 50, LV_ANIM_OFF);
  lv_obj_set_style_bg_color(slider_vol, lv_color_hex(0x00CC00), LV_PART_INDICATOR);
  lv_obj_set_style_bg_img_src(slider_vol, &wa_vol_knob, LV_PART_KNOB);
  lv_obj_set_style_bg_opa(slider_vol, LV_OPA_TRANSP, LV_PART_KNOB);
  lv_obj_set_ext_click_area(slider_vol, 6);
  lv_obj_add_event_cb(slider_vol, [](lv_event_t *e) {
    current_volume = lv_slider_get_value(slider_vol) / 100.0f;
  }, LV_EVENT_VALUE_CHANGED, NULL);

  slider_bal = lv_slider_create(deck);
  lv_obj_set_size(slider_bal, 30, 5);
  lv_obj_set_pos(slider_bal, 180, 60);
  lv_obj_set_style_radius(slider_bal, 0, LV_PART_MAIN);
  lv_obj_set_style_radius(slider_bal, 0, LV_PART_INDICATOR);
  lv_slider_set_range(slider_bal, 0, 100);
  lv_slider_set_value(slider_bal, 50, LV_ANIM_OFF);
  lv_obj_set_style_bg_opa(slider_bal, LV_OPA_TRANSP, LV_PART_INDICATOR);
  lv_obj_set_style_bg_img_src(slider_bal, &wa_vol_knob, LV_PART_KNOB);
  lv_obj_set_style_bg_opa(slider_bal, LV_OPA_TRANSP, LV_PART_KNOB);
  lv_obj_set_ext_click_area(slider_bal, 6);
  lv_obj_add_event_cb(slider_bal, [](lv_event_t *e) {
    current_balance = lv_slider_get_value(slider_bal) / 100.0f;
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
  lv_obj_set_ext_click_area(slider_pos, 8);

  lv_obj_add_event_cb(slider_pos, [](lv_event_t *e) {
    user_seeking = true;
  }, LV_EVENT_PRESSED, NULL);

  lv_obj_add_event_cb(slider_pos, [](lv_event_t *e) {
    user_seeking = false;
    if (!mp3_file || track_total_bytes == 0) return;

    int permille = lv_slider_get_value(slider_pos);
    uint32_t target_byte = ((uint64_t)track_total_bytes * permille) / 1000;
    target_byte &= ~0x1FFUL;

    File32 *f32 = static_cast<File32 *>(mp3_file);
    if (f32 && f32->seekSet(target_byte)) {
      if (pcm_ring) pcm_ring->reset();
      if (track_duration_sec > 0) {
        uint32_t new_sec = (track_duration_sec * permille) / 1000;
        track_start_ms = millis() - (new_sec * 1000UL);
        paused_elapsed_ms = new_sec * 1000UL;
      }
    }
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

  // --- View A: Playlist ---
  playlist_list = lv_list_create(scr);
  lv_obj_set_size(playlist_list, panel_w, panel_h);
  lv_obj_set_pos(playlist_list, panel_x, panel_y);
  lv_obj_set_style_radius(playlist_list, 0, 0);
  lv_obj_set_style_bg_color(playlist_list, lv_color_hex(0x000000), 0);
  lv_obj_set_style_border_color(playlist_list, lv_color_hex(0x2E2E3C), 0);
  lv_obj_set_style_border_width(playlist_list, 2, 0);
  lv_obj_set_style_pad_all(playlist_list, 2, 0);

  // --- View B: 10-Band Winamp Equalizer (Hidden initially) ---
  eq_panel = lv_obj_create(scr);
#if defined(ST7796_DRIVER)
  lv_obj_set_size(eq_panel, panel_w, panel_y);
#else
  lv_obj_set_size(eq_panel, panel_w, panel_h);
#endif
  lv_obj_set_pos(eq_panel, panel_x, panel_y);
  lv_obj_set_style_radius(eq_panel, 0, 0);
  lv_obj_set_style_bg_color(eq_panel, lv_color_hex(0x10101C), 0);
  lv_obj_set_style_border_color(eq_panel, lv_color_hex(0x2E2E3C), 0);
  lv_obj_set_style_border_width(eq_panel, 2, 0);
  lv_obj_set_style_pad_all(eq_panel, 4, 0);
  lv_obj_clear_flag(eq_panel, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_add_flag(eq_panel, LV_OBJ_FLAG_HIDDEN);

  // "FLAT" reset button on top-right of EQ panel
  lv_obj_t *btn_flat = lv_btn_create(eq_panel);
  lv_obj_set_size(btn_flat, 38, 11);
  lv_obj_set_style_radius(btn_flat, 0, 0);
  lv_obj_align(btn_flat, LV_ALIGN_TOP_RIGHT, -2, -2);
  lv_obj_set_style_bg_color(btn_flat, lv_color_hex(0xBBBBCC), 0);
  lv_obj_set_style_text_color(btn_flat, lv_color_hex(0x000000), 0);
  lv_obj_t *lbl_flat = lv_label_create(btn_flat);
  lv_label_set_text(lbl_flat, "FLAT");
  lv_obj_set_style_text_font(lbl_flat, &lv_font_montserrat_8, 0);
  lv_obj_center(lbl_flat);

  // 10 vertical EQ sliders sized cleanly inside both 320x240 and 480x320
#if defined(ST7796_DRIVER)
  int slider_h = panel_y - 42;
#else
  int slider_h = panel_h - 42;
#endif
  int col_step = (panel_w - 24) / 10;
  const char *band_lbls[10] = {"60", "170", "310", "600", "1K", "3K", "6K", "12K", "14K", "16K"};

  for (int b = 0; b < 10; b++) {
    int sx = 10 + b * col_step;
    lv_obj_t *s = lv_slider_create(eq_panel);
    lv_obj_set_size(s, 6, slider_h);
    lv_obj_set_pos(s, sx, 16);
    lv_obj_set_style_radius(s, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(s, 0, LV_PART_INDICATOR);
    lv_slider_set_range(s, 0, 100);
    lv_slider_set_value(s, eq_bands[b], LV_ANIM_OFF);
    lv_obj_set_style_bg_color(s, lv_color_hex(0x00CC00), LV_PART_INDICATOR);
    lv_obj_set_style_bg_img_src(s, &wa_pos_knob, LV_PART_KNOB);
    lv_obj_set_style_bg_opa(s, LV_OPA_TRANSP, LV_PART_KNOB);
    lv_obj_set_ext_click_area(s, 8);

    lv_obj_add_event_cb(s, [](lv_event_t *e) {
      int band = (int)(intptr_t)lv_event_get_user_data(e);
      lv_obj_t *target = (lv_obj_t *)lv_event_get_target(e);
      eq_bands[band] = lv_slider_get_value(target);
      recalc_eq_gains();
    }, LV_EVENT_VALUE_CHANGED, (void *)(intptr_t)b);

    lv_obj_t *bl = lv_label_create(eq_panel);
    lv_label_set_text(bl, band_lbls[b]);
    lv_obj_set_style_text_font(bl, &lv_font_montserrat_8, 0);
    lv_obj_set_style_text_color(bl, lv_color_hex(0xAAAACC), 0);
    lv_obj_set_pos(bl, sx - 3, 17 + slider_h);
  }

  lv_obj_add_event_cb(btn_flat, [](lv_event_t *e) {
    for (int b = 0; b < 10; b++) {
      eq_bands[b] = 50;
      lv_obj_t *sl = lv_obj_get_child(eq_panel, 1 + b * 2);
      if (sl) lv_slider_set_value(sl, 50, LV_ANIM_OFF);
    }
    recalc_eq_gains();
  }, LV_EVENT_CLICKED, NULL);
}

void populate_playlist() {
  playlist.clear();
  int raw_count = source.size();
  for (int i = 0; i < raw_count; i++) {
    source.selectStream(i);
    const char *path = source.toStr();
    if (!path || strlen(path) == 0) break;
    playlist.push_back({ i, clean_filename(path) });
  }

  std::sort(playlist.begin(), playlist.end(), [](const TrackItem &a, const TrackItem &b) {
    return strcasecmp(a.display.c_str(), b.display.c_str()) < 0;
  });

  track_count = playlist.size();
  for (int i = 0; i < track_count; i++) {
    String item_label = String(i + 1) + ". " + playlist[i].display;
    lv_obj_t *btn = lv_list_add_btn(playlist_list, NULL, item_label.c_str());
    lv_obj_set_style_bg_color(btn, lv_color_hex(0x000000), 0);
    lv_obj_set_style_text_color(btn, lv_color_hex(0x00FF00), 0);
    lv_obj_set_style_text_font(btn, &lv_font_montserrat_10, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_set_style_pad_ver(btn, 2, 0);
    lv_obj_set_style_pad_hor(btn, 4, 0);
    lv_obj_add_event_cb(btn, [](lv_event_t *e) {
      select_track((int)(intptr_t)lv_event_get_user_data(e));
    }, LV_EVENT_CLICKED, (void *)(intptr_t)i);
  }
}

void update_spectrum_canvas() {
  if (!pcm_ring || pcm_ring->available() < 16384) return;
  int peak = is_playing ? live_peak : 0;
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
    int x0 = 1 + i * 5;
    for (int y = 0; y < h; y++) {
      int py = (VIS_H - 1) - y;
      lv_color_t col = (y > 11) ? c_red : ((y > 7) ? c_yellow : c_green);
      for (int dx = 0; dx < 3; dx++) {
        lv_canvas_set_px_color(vis_canvas, x0 + dx, py, col);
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

    bmpFile.write((uint8_t *)(color_p + row * w), w * 2);
  }
  lv_disp_flush_ready(disp);
}

bool save_screenshot_bmp(const char *path) {
  auto &sd = source.getAudioFs();
  if (!sd.vol()) return false;

  bool was_playing = is_playing;
  is_playing = false;
  delay(5);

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

void setup() {
  Serial.begin(115200);
  delay(200);
  esp_bt_controller_mem_release(ESP_BT_MODE_BLE);
  Serial.printf("Free heap at start: %u bytes\n\r", ESP.getFreeHeap());
  randomSeed(esp_random());
  analogReadResolution(12);
  pinMode(AUDIO_EN_PIN, OUTPUT);
  digitalWrite(AUDIO_EN_PIN, HIGH);
  pinMode(TFT_BL, OUTPUT);
  digitalWrite(TFT_BL, TFT_BACKLIGHT_ON);
  sdSPI.begin(SYS_SD_CLK, SYS_SD_D0, SYS_SD_CMD, SYS_SD_CS);
  delay(200);

  bool no_sd = false; 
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
  tft.calibrateTouch(calData, TFT_RED, TFT_BLUE, TFT_WIDTH/20);
  tft.setTouch(calData);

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
  Serial.printf("Free heap after lvgl init: %u bytes\n\r", ESP.getFreeHeap());

  build_winamp_ui();
  populate_playlist();
  select_track(0);
  lv_tick_inc(10);
  lv_timer_handler();

  Serial.printf("Free heap before BT start: %u bytes\n\r", ESP.getFreeHeap());

  pcm_ring = new RingBuffer<uint8_t>(24576);
  decoder = new MP3DecoderHelix();
  dec_stream = new EncodedAudioStream(&ring_out, decoder);
  dec_stream->begin();
  a2dp_source = new BluetoothA2DPSource();
  a2dp_source->set_auto_reconnect(false);
  a2dp_source->clean_last_connection();
  a2dp_source->set_data_callback_in_frames(get_bt_audio_data);
  char speaker_name[32];
  speaker_name[0] = '\0';
  if (get_bt_name(speaker_name, sizeof(speaker_name)) and speaker_name[0] != '\0') {
    a2dp_source->start(speaker_name);
  }

  Serial.printf("Free heap after BT start: %u bytes\n\r", ESP.getFreeHeap());
}

void loop() {
  static uint8_t mp3_buf[256];
  if (is_playing && a2dp_source && a2dp_source->is_connected() && mp3_file) {
    int iterations = 0;
    while (pcm_ring->availableForWrite() >= 5120 && iterations < 20) {
      size_t n = mp3_file->readBytes(mp3_buf, sizeof(mp3_buf));
      if (n > 0) {
        dec_stream->write(mp3_buf, n);
      } else {
        int next_idx = pick_next_track(true);
        if (next_idx >= 0) {
          select_track(next_idx);
        } else {
          select_track(0);
          is_playing = false;
        }
        break;
     }
     iterations++;
    }
  }
  static uint32_t last_lvgl = millis();
  uint32_t now = millis();
  uint32_t elapsed = now - last_lvgl;
  if (elapsed >= 100) {
    last_lvgl = now;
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
    uint32_t sec = (is_playing ? (now - track_start_ms) : paused_elapsed_ms) / 1000;
    char tbuf_min[6];
    char tbuf_sec[6];
    snprintf(tbuf_min, sizeof(tbuf_min), "%02lu", (sec / 60) % 100);
    snprintf(tbuf_sec, sizeof(tbuf_sec), "%02lu", sec % 60);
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
      if (fi.bitrate > 0) {
        track_duration_sec = (track_total_bytes * 8ULL) / fi.bitrate;
      }
      if (!user_seeking && mp3_file && slider_pos) {
        uint32_t rem = mp3_file->available();
        uint32_t played = (track_total_bytes > rem) ? (track_total_bytes - rem) : 0;
        int permille = (int)(((uint64_t)played * 1000ULL) / track_total_bytes);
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
      save_screenshot_bmp("/screenshot.bmp");
      delay(2000);
    }
  }
  delay(1);
}

