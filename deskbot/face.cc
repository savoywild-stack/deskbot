#include "face.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>

#include "application.h"

#define TAG "Face"

namespace {
constexpr int kFrameMs = 33;
constexpr float kEyeX = 62, kEyeY = -24, kMouthY = 54;  // from the middle of the face
constexpr int kEyeW = 92, kEyeH = 108, kMouthW = 150, kMouthH = 84;
constexpr int kTop = 26;               // status line
constexpr float kFaceHeight = 176;     // needed by the full-size face
constexpr int64_t kSpeakerDelayUs = 30 * 1000;  // the speaker's buffer holds 0 to 60 ms
constexpr uint32_t kDrowsyMs = 3 * 60 * 1000, kSleepMs = 5 * 60 * 1000;

struct Color {
    float r, g, b;
};
constexpr Color kBlack{0, 0, 0}, kSkin{246, 233, 208}, kInside{122, 38, 18}, kTongue{238, 122, 46};

enum Mood { kNeutral, kHappy, kLaugh, kSad, kAngry, kSurprised, kThinking, kWink, kSleepy, kConfused, kLoving, kCool };

struct Name {
    const char* name;
    Mood mood;
};
// The names that the xiaozhi server and the program itself use.
constexpr Name kNames[] = {
    {"neutral", kNeutral},     {"happy", kHappy},         {"relaxed", kHappy},      {"delicious", kHappy},
    {"confident", kCool},      {"cool", kCool},           {"laughing", kLaugh},     {"funny", kLaugh},
    {"silly", kLaugh},         {"sad", kSad},             {"crying", kSad},         {"angry", kAngry},
    {"surprised", kSurprised}, {"shocked", kSurprised},   {"thinking", kThinking},  {"winking", kWink},
    {"sleepy", kSleepy},       {"confused", kConfused},   {"embarrassed", kLoving}, {"loving", kLoving},
    {"kissy", kLoving},        {"error", kSad},           {"cloud_off", kSad},      {"warning", kConfused},
};
// What the assistant says also changes its face. The first match counts.
constexpr Name kWords[] = {
    {"هههه", kLaugh},     {"نكتة", kLaugh},     {"للأسف", kSad},       {"للاسف", kSad},     {"سمح ليا", kSad},
    {"آسف", kSad},        {"ماقدرتش", kSad},    {"ما قدرتش", kSad},    {"واو", kSurprised}, {"عجيب", kSurprised},
    {"كنبغي", kLoving},   {"مبروك", kLaugh},    {"مرحبا", kHappy},     {"السلام", kHappy},  {"ممتاز", kHappy},
    {"زوين", kHappy},     {"بالصحة", kHappy},   {"الحمد لله", kHappy}, {"شكرا", kHappy},    {"العفو", kHappy},
    {"بسلامة", kWink},    {"تهلا", kWink},      {"ما فهمتش", kConfused}, {"مافهمتش", kConfused},
};

float Clamp(float v, float low = 0, float high = 1) { return v < low ? low : v > high ? high : v; }

uint16_t Mix(const Color& a, const Color& b, float t) {
    int r = static_cast<int>(a.r + (b.r - a.r) * t), g = static_cast<int>(a.g + (b.g - a.g) * t),
        c = static_cast<int>(a.b + (b.b - a.b) * t);
    return static_cast<uint16_t>((r >> 3) << 11 | (g >> 2) << 5 | c >> 3);
}

Color Blend(const Color& a, const Color& b, float t) {
    return {a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t};
}

uint32_t NowMs() { return static_cast<uint32_t>(esp_timer_get_time() / 1000); }

float Decibels(const int16_t* pcm, size_t n) {
    int64_t sum = 0;
    for (size_t i = 0; i < n; i++) {
        sum += static_cast<int32_t>(pcm[i]) * pcm[i];
    }
    return n == 0 ? 0 : 10 * log10f(static_cast<float>(sum) / n + 1);
}
}  // namespace

DeskbotFace& DeskbotFace::GetInstance() {
    static DeskbotFace face;
    return face;
}

uint32_t DeskbotFace::Random(uint32_t from, uint32_t to) {
    random_ ^= random_ << 13;
    random_ ^= random_ >> 17;
    random_ ^= random_ << 5;
    return from + random_ % (to - from);
}

bool DeskbotFace::AddCanvas(lv_obj_t* parent, Canvas& canvas, int w, int h, lv_color_format_t format) {
    canvas.w = w;
    canvas.h = h;
    canvas.stride = lv_draw_buf_width_to_stride(w, format);
    canvas.data = static_cast<uint8_t*>(
        heap_caps_calloc(1, canvas.stride * h + LV_DRAW_BUF_ALIGN, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (canvas.data == nullptr) {
        return false;
    }
    canvas.data = static_cast<uint8_t*>(lv_draw_buf_align(canvas.data, format));
    canvas.obj = lv_canvas_create(parent);
    lv_canvas_set_buffer(canvas.obj, canvas.data, w, h, format);
    return true;
}

void DeskbotFace::Create(lv_obj_t* parent, lv_obj_t* const* caption) {
    if (caption_ != nullptr) {
        return;
    }
    lv_obj_set_size(parent, LV_HOR_RES, LV_VER_RES);
    lv_obj_align(parent, LV_ALIGN_CENTER, 0, 0);
    lv_obj_remove_flag(parent, LV_OBJ_FLAG_SCROLLABLE);
    line_ = static_cast<uint8_t*>(heap_caps_calloc(1, kMouthW * kMouthH, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (line_ == nullptr || !AddCanvas(parent, mouth_, kMouthW, kMouthH, LV_COLOR_FORMAT_RGB565)) {
        ESP_LOGE(TAG, "No memory for the face");
        return;
    }
    for (auto& cheek : cheeks_) {
        cheek = lv_obj_create(parent);
        lv_obj_remove_style_all(cheek);
        lv_obj_set_size(cheek, 34, 16);
        lv_obj_set_style_radius(cheek, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(cheek, lv_color_hex(0xEE7A2E), 0);
        lv_obj_set_style_bg_opa(cheek, LV_OPA_TRANSP, 0);
    }
    for (auto& eye : eyes_) {  // only a shape in one color, so that it can lie over the mouth
        if (!AddCanvas(parent, eye, kEyeW, kEyeH, LV_COLOR_FORMAT_A8)) {
            ESP_LOGE(TAG, "No memory for the face");
            return;
        }
        lv_obj_set_style_image_recolor(eye.obj, lv_color_hex(0xF6E9D0), 0);
        lv_obj_set_style_image_recolor_opa(eye.obj, LV_OPA_COVER, 0);
    }
    sleep_label_ = lv_label_create(parent);
    lv_label_set_text(sleep_label_, "");
    lv_obj_set_style_text_color(sleep_label_, lv_color_hex(0xF6E9D0), 0);
    caption_ = caption;
    active_at_ = NowMs();
    next_blink_ = active_at_ + 1500;
    next_look_ = active_at_ + 2500;
    lv_timer_create(OnTimer, kFrameMs, this);
    Step();
}

bool DeskbotFace::SetEmotion(const char* name) {
    if (caption_ == nullptr) {
        return false;
    }
    emotion_ = kNeutral;
    for (const auto& entry : kNames) {
        if (name != nullptr && strcmp(name, entry.name) == 0) {
            emotion_ = entry.mood;
        }
    }
    emotion_at_ = NowMs();
    if (emotion_ != kNeutral) {
        active_at_ = emotion_at_;
    }
    return true;
}

void DeskbotFace::OnText(const char* role, const char* text) {
    if (role == nullptr || text == nullptr || text[0] == '\0') {
        return;
    }
    uint32_t now = NowMs();
    active_at_ = now;
    if (strcmp(role, "user") == 0) {
        asked_ = true;
        asked_at_ = now;
    } else if (strcmp(role, "assistant") == 0) {
        asked_ = false;
        for (const auto& entry : kWords) {
            if (strstr(text, entry.name) != nullptr) {
                emotion_ = entry.mood;
                emotion_at_ = now;
                break;
            }
        }
    }
}

void DeskbotFace::Spoken(const int16_t* pcm, size_t samples, int rate) {
    int64_t now = esp_timer_get_time();
    if (rate <= 0) {
        return;
    }
    play_end_ = std::max(play_end_, now);
    size_t piece = static_cast<size_t>(rate) * kSlotMs / 1000;
    for (size_t from = 0; from + piece / 2 <= samples; from += piece) {
        size_t n = std::min(piece, samples - from);
        const int16_t* p = pcm + from;
        float db = Decibels(p, n);
        // Bright sounds (s, i) pull the mouth wide, dark ones (o, u) make it round.
        float sum = 1, change = 1;
        for (size_t i = 1; i < n; i++) {
            float d = static_cast<float>(p[i]) - p[i - 1];
            change += d * d;
            sum += static_cast<float>(p[i]) * p[i];
        }
        float hz = asinf(Clamp(sqrtf(change / sum) / 2)) * rate / 3.14159f;
        float shape = Clamp((log2f(std::max(hz, 100.0f)) - 8.6f) / 2.8f);  // 390 Hz ... 2.7 kHz
        peak_db_ = std::max(std::max(db, peak_db_ - 0.05f), 58.0f);
        float level = Clamp((db - (peak_db_ - 24)) / 22);
        int64_t at = play_end_ + static_cast<int64_t>(from) * 1000000 / rate;
        uint32_t slot = static_cast<uint32_t>(at / 1000 / kSlotMs);
        slots_[slot % kSlots] = (slot & 0xFFFF) << 16 | static_cast<uint32_t>(level * 255) << 8 |
                                static_cast<uint32_t>(shape * 255);
    }
    play_end_ += static_cast<int64_t>(samples) * 1000000 / rate;
    // The caller waits until the speaker takes the sound, so it can never be further ahead than this.
    play_end_ = std::min(play_end_, now + 400 * 1000);
}

void DeskbotFace::Heard(const int16_t* pcm, size_t samples) {
    float level = Clamp((Decibels(pcm, samples) - 46) / 26);
    heard_ = (NowMs() & 0xFFFFFF) << 8 | static_cast<uint32_t>(level * 255);
}

void DeskbotFace::Voice(uint32_t now, float& level, float& shape) {
    uint32_t slot = static_cast<uint32_t>((esp_timer_get_time() - kSpeakerDelayUs) / 1000 / kSlotMs);
    uint32_t value = slots_[slot % kSlots];
    level = shape = 0;
    if (value >> 16 == (slot & 0xFFFF)) {
        level = (value >> 8 & 255) / 255.0f;
        shape = (value & 255) / 255.0f;
    }
}

void DeskbotFace::Blink(uint32_t now) {
    constexpr uint32_t kLength = 190;
    if (blink_at_ == 0 && static_cast<int32_t>(now - next_blink_) >= 0) {
        blink_at_ = now;
    }
    blink_ = 1;
    if (blink_at_ != 0) {
        float t = static_cast<float>(now - blink_at_) / kLength;
        if (t >= 1) {
            blink_at_ = 0;
            double_blink_ = !double_blink_ && Random(0, 5) == 0;
            next_blink_ = now + (double_blink_ ? 120 : Random(2200, 5600));
        } else {
            blink_ = t < 0.4f ? 1 - t / 0.4f : (t - 0.4f) / 0.6f;
        }
    }
}

void DeskbotFace::Look(uint32_t now) {
    if (static_cast<int32_t>(now - next_look_) < 0) {
        return;
    }
    bool away = look_x_ == 0 && look_y_ == 0;
    look_x_ = away ? static_cast<float>(Random(0, 25)) - 12 : 0;
    look_y_ = away ? static_cast<float>(Random(0, 11)) - 6 : 0;
    next_look_ = now + (away ? Random(700, 1800) : Random(2500, 6500));
}

void DeskbotFace::PickGoal(uint32_t now, float voice, float shape) {
    int state = Application::GetInstance().GetDeviceState();
    if (state != last_state_) {
        if (state == kDeviceStateConnecting) {
            next_blink_ = now;  // a blink shows that the call was noticed
        }
        if (state != kDeviceStateListening) {
            asked_ = false;
        }
        last_state_ = state;
    }
    if (state != kDeviceStateIdle) {
        active_at_ = now;
    }
    bool speaking = state == kDeviceStateSpeaking || state == kDeviceStateNotifying;
    uint32_t mood_time = state == kDeviceStateIdle ? 8000 : 5000;
    if (emotion_ != kNeutral && now - emotion_at_ > mood_time) {
        emotion_ = kNeutral;
    }

    uint32_t heard = heard_;
    float ear = ((now - (heard >> 8)) & 0xFFFFFF) < 200 ? (heard & 255) / 255.0f : 0;

    Pose g;
    int mood = emotion_;
    uint32_t quiet = now - active_at_;
    if (mood == kNeutral) {
        if (state == kDeviceStateConnecting || state == kDeviceStateActivating || state == kDeviceStateUpgrading) {
            mood = kThinking;
        } else if (state == kDeviceStateListening && asked_ && ear < 0.35f && now - asked_at_ > 500 &&
                   now - asked_at_ < 9000) {
            mood = kThinking;  // the question is complete, the answer is on its way
        } else if (state == kDeviceStateFatalError) {
            mood = kSad;
        } else if (state == kDeviceStateIdle && quiet > kDrowsyMs) {
            mood = kSleepy;
        }
    }
    Look(now);
    g.look_x = look_x_;
    g.look_y = look_y_;
    if (state == kDeviceStateListening) {  // wide, attentive eyes that follow the user's voice
        g.eye_w = 58;
        g.eye_h = 82 + ear * 12;
        g.look_x *= 0.3f;
        g.look_y = -2 - ear * 3;
        g.mouth_w = 24;
        g.smile = 8;
    } else if (speaking) {
        g.look_x *= 0.5f;
        g.look_y *= 0.5f;
        g.eye_h = 76 + voice * 6;
        g.look_y -= voice * 3;
    }
    switch (mood) {
        case kHappy:
            g.cheek = 0.34f;
            g.smile = 16;
            g.mouth_w = 42;
            g.blush = 0.55f;
            break;
        case kLaugh:
            g.cheek = 0.62f;
            g.smile = 20;
            g.mouth_w = 48;
            g.mouth_open = speaking ? 0 : 20;
            g.blush = 0.7f;
            break;
        case kSad:
            g.tilt = -0.32f;
            g.lid = 0.12f;
            g.smile = -11;
            g.mouth_w = 30;
            g.look_y += 5;
            break;
        case kAngry:
            g.tilt = 0.36f;
            g.lid = 0.12f;
            g.smile = -7;
            break;
        case kSurprised:
            g.eye_w = 62;
            g.eye_h = 92;
            g.mouth_w = 17;
            g.mouth_open = 26;
            g.smile = 0;
            break;
        case kThinking:
            g.look_x = 13 * sinf(now * 0.0016f) + 4;
            g.look_y = -11;
            g.lid = 0.1f;
            g.uneven = 0.12f;
            g.mouth_w = 17;
            g.mouth_x = 10;
            g.smile = 2;
            break;
        case kWink:
            g.smile = 15;
            g.mouth_w = 40;
            g.cheek = 0.2f;
            g.uneven = now - emotion_at_ < 900 ? 1.0f : 0;
            break;
        case kSleepy:
            g.lid = quiet > kSleepMs || emotion_ == kSleepy ? 1 : 0.5f;
            g.look_x = 0;
            g.look_y = 5 + 3 * sinf(now * 0.0018f);  // slow breathing
            g.mouth_w = 15;
            g.smile = 4;
            break;
        case kConfused:
            g.uneven = 0.3f;
            g.tilt = -0.1f;
            g.mouth_w = 22;
            g.mouth_x = 6;
            g.smile = -4;
            break;
        case kLoving:
            g.cheek = 0.45f;
            g.smile = 15;
            g.mouth_w = 36;
            g.blush = 1;
            break;
        case kCool:
            g.lid = 0.3f;
            g.smile = 12;
            g.mouth_w = 38;
            g.mouth_x = 5;
            break;
        default:
            break;
    }
    if (speaking) {
        float talk = powf(voice, 1.15f);
        g.mouth_open = std::max(g.mouth_open * 0.4f, talk * (46 - 16 * shape));
        if (voice > 0.08f) {
            g.mouth_w = g.mouth_w * 0.35f + (22 + 30 * shape) * 0.65f + 5 * talk;
            g.smile *= 0.75f;
        }
    }

    // Text at the bottom pushes the face up and makes it smaller, so they never cover each other.
    float bottom = LV_VER_RES;
    lv_obj_t* caption = caption_ != nullptr ? *caption_ : nullptr;
    if (caption != nullptr && !lv_obj_has_flag(caption, LV_OBJ_FLAG_HIDDEN)) {
        bottom -= lv_obj_get_height(caption);
    }
    float room = std::max(bottom - kTop, 60.0f);
    g.scale = Clamp(room / kFaceHeight, 0.42f, 1.0f);
    g.shift = kTop + room / 2 - LV_VER_RES / 2.0f;
    goal_ = g;
}

bool DeskbotFace::Changed(Canvas& canvas, const float (&values)[12]) {
    bool changed = canvas.fresh;
    for (int i = 0; i < 12; i++) {
        changed |= fabsf(values[i] - canvas.drawn[i]) > 0.12f;
    }
    if (changed) {
        memcpy(canvas.drawn, values, sizeof(values));
        canvas.fresh = false;
    }
    return changed;
}

void DeskbotFace::DrawEye(Canvas& canvas, int side) {
    const Pose& p = now_;
    float s = p.scale;
    float smaller = side == 0 ? 1 - Clamp(p.uneven) : 1;
    float w = p.eye_w * s / 2;
    float full = p.eye_h * s * (p.uneven > 0.8f ? 1 : smaller) / 2;
    float open = Clamp(std::min(blink_, p.uneven > 0.8f ? smaller : 1.0f) * (1 - Clamp((p.lid - 0.6f) / 0.4f)));
    float h = std::max(full * open, 3.5f * s);
    float lid = p.lid > 0.6f ? 0.6f * (1 - (p.lid - 0.6f) / 0.4f) : p.lid;
    float cheek = p.cheek * Clamp(open * 1.5f);
    float cx = canvas.w / 2.0f + p.look_x * s, cy = canvas.h / 2.0f + p.look_y * s;
    float tilt = (side == 0 ? 1 : -1) * p.tilt * open;
    const float values[12] = {s * 60, w, h, lid * 60, cheek * 60, cx, cy, tilt * 60};
    if (!Changed(canvas, values)) {
        return;
    }
    float r = std::min({26 * s, w, h});
    float top = cy - h + lid * 2 * h, bottom = cy + h - cheek * 1.15f * h;
    float slope = sqrtf(1 + tilt * tilt);
    for (int y = 0; y < canvas.h; y++) {
        uint8_t* row = canvas.data + y * canvas.stride;
        float dy = y + 0.5f - cy;
        if (fabsf(dy) > h + 1) {
            memset(row, 0, canvas.w);
            continue;
        }
        float qy = fabsf(dy) - (h - r);
        for (int x = 0; x < canvas.w; x++) {
            float dx = x + 0.5f - cx;
            float qx = fabsf(dx) - (w - r);
            float d = qx > 0 && qy > 0 ? sqrtf(qx * qx + qy * qy) - r : std::max(qx, qy) - r;
            float cover = Clamp(0.5f - d);
            if (cover > 0) {
                if (p.tilt != 0 || lid > 0) {
                    float edge = top + tilt * dx + fabsf(tilt) * w * 0.6f;
                    cover *= Clamp((y + 0.5f - edge) / slope + 0.5f);
                }
                if (cheek > 0.01f) {  // a round cheek rises from below
                    float u = dx / w;
                    float edge = bottom + cheek * h * 0.9f * u * u;
                    cover *= Clamp((edge - y - 0.5f) * 0.8f + 0.5f);
                }
            }
            row[x] = static_cast<uint8_t>(cover * 255);
        }
    }
    lv_obj_invalidate(canvas.obj);
}

void DeskbotFace::DrawMouth() {
    const Pose& p = now_;
    float s = p.scale;
    float w = p.mouth_w * s, open = p.mouth_open * s, smile = p.smile * s;
    float cx = mouth_.w / 2.0f, cy = mouth_.h / 2.0f - 4 * s;
    const float values[12] = {s * 60, w, open, smile};
    if (!Changed(mouth_, values)) {
        return;
    }
    // The lips: a round pen follows the upper and the lower curve.
    float lip = 3.6f * s;
    memset(line_, 0, kMouthW * kMouthH);
    int steps = static_cast<int>(3.2f * (w + open) / 1.2f) + 8;
    for (int i = 0; i <= steps; i++) {
        float angle = 3.14159f * i / steps;
        float u = cosf(angle), round = sinf(angle);
        for (int half = 0; half < (open > 0.5f ? 2 : 1); half++) {
            float px = cx + u * w;
            float py = cy + smile * (0.5f - u * u) + (half == 0 ? -0.34f : 0.66f) * open * round;
            int y1 = std::max(static_cast<int>(py - lip - 1), 0), y2 = std::min(static_cast<int>(py + lip + 1), kMouthH - 1);
            int x1 = std::max(static_cast<int>(px - lip - 1), 0), x2 = std::min(static_cast<int>(px + lip + 1), kMouthW - 1);
            for (int y = y1; y <= y2; y++) {
                for (int x = x1; x <= x2; x++) {
                    float dx = x + 0.5f - px, dy = y + 0.5f - py;
                    auto cover = static_cast<uint8_t>(Clamp(lip - sqrtf(dx * dx + dy * dy) + 0.5f) * 255);
                    uint8_t& old = line_[y * kMouthW + x];
                    old = std::max(old, cover);
                }
            }
        }
    }
    float tongue_y = cy + smile * 0.5f + open * 0.66f;
    for (int y = 0; y < kMouthH; y++) {
        auto* row = reinterpret_cast<uint16_t*>(mouth_.data + y * mouth_.stride);
        const uint8_t* line = line_ + y * kMouthW;
        for (int x = 0; x < kMouthW; x++) {
            float u = (x + 0.5f - cx) / w;
            bool inside = false;
            if (open > 0.5f && u > -1 && u < 1) {
                float round = sqrtf(1 - u * u), from_middle = y + 0.5f - cy - smile * (0.5f - u * u);
                inside = from_middle > -0.34f * open * round && from_middle < 0.66f * open * round;
            }
            if (!inside) {
                row[x] = line[x] == 0 ? 0 : Mix(kBlack, kSkin, line[x] / 255.0f);
                continue;
            }
            // the tongue is a soft hill on the lower lip
            float tx = (x + 0.5f - cx) / (w * 0.62f + 1), ty = (y + 0.5f - tongue_y) / (open * 0.42f + 1);
            float tongue = Clamp((1 - sqrtf(tx * tx + ty * ty)) * open * 0.4f + 0.5f);
            row[x] = Mix(Blend(kInside, kTongue, tongue), kSkin, line[x] / 255.0f);
        }
    }
    lv_obj_invalidate(mouth_.obj);
}

void DeskbotFace::OnTimer(lv_timer_t* timer) {
    static_cast<DeskbotFace*>(lv_timer_get_user_data(timer))->Step();
}

void DeskbotFace::Step() {
    uint32_t now = NowMs();
    float voice, shape;
    Voice(now, voice, shape);
    PickGoal(now, voice, shape);
    Blink(now);

    auto move = [](float& value, float goal, float speed) { value += (goal - value) * speed; };
    Pose &p = now_, &g = goal_;
    move(p.eye_w, g.eye_w, 0.3f);
    move(p.eye_h, g.eye_h, 0.35f);
    move(p.lid, g.lid, 0.22f);
    move(p.tilt, g.tilt, 0.3f);
    move(p.cheek, g.cheek, 0.3f);
    move(p.uneven, g.uneven, 0.4f);
    move(p.look_x, g.look_x, 0.35f);
    move(p.look_y, g.look_y, 0.35f);
    move(p.mouth_w, g.mouth_w, 0.5f);
    move(p.mouth_open, g.mouth_open, g.mouth_open > p.mouth_open ? 0.75f : 0.5f);
    move(p.smile, g.smile, 0.35f);
    move(p.mouth_x, g.mouth_x, 0.3f);
    move(p.blush, g.blush, 0.2f);
    move(p.scale, g.scale, 0.3f);
    move(p.shift, g.shift, 0.3f);
    if (fabsf(p.tilt) < 0.004f) {
        p.tilt = 0;
    }

    DrawEye(eyes_[0], 0);
    DrawEye(eyes_[1], 1);
    DrawMouth();

    int cx = LV_HOR_RES / 2;
    float cy = LV_VER_RES / 2.0f + p.shift;
    for (int i = 0; i < 2; i++) {
        float side = i == 0 ? -1 : 1;
        lv_obj_set_pos(eyes_[i].obj, cx + lroundf(side * kEyeX * p.scale) - kEyeW / 2,
                       lroundf(cy + kEyeY * p.scale) - kEyeH / 2);
        lv_obj_set_size(cheeks_[i], lroundf(34 * p.scale), lroundf(16 * p.scale));
        lv_obj_set_pos(cheeks_[i], cx + lroundf((side * 112 - 17) * p.scale), lroundf(cy + 30 * p.scale));
        lv_opa_t blush = static_cast<lv_opa_t>(Clamp(p.blush) * 200);
        if (blush < 6) {
            blush = 0;
        }
        if (lv_obj_get_style_bg_opa(cheeks_[i], LV_PART_MAIN) != blush) {
            lv_obj_set_style_bg_opa(cheeks_[i], blush, 0);
        }
    }
    lv_obj_set_pos(mouth_.obj, cx + lroundf(p.mouth_x * p.scale) - kMouthW / 2,
                   lroundf(cy + kMouthY * p.scale) - kMouthH / 2);

    int step = p.lid > 0.9f ? static_cast<int>(now / 900 % 4) : 0;
    if (step != sleep_step_) {
        static constexpr const char* kSnore[] = {"", "z", "z Z", "z Z Z"};
        lv_label_set_text_static(sleep_label_, kSnore[step]);
        lv_obj_set_pos(sleep_label_, cx + 92, lroundf(cy) - 74);
        sleep_step_ = step;
    }
}
