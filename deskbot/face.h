#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <lvgl.h>

// The moving face of deskbot: eyes that blink and look around, and a mouth that follows the voice.
// Create, SetEmotion and OnText need the display lock. Spoken and Heard may be called from any task.
class DeskbotFace {
public:
    static DeskbotFace& GetInstance();

    // caption: where the display keeps its text bar; the face makes room for it
    void Create(lv_obj_t* parent, lv_obj_t* const* caption);
    bool SetEmotion(const char* name);  // false until the face exists
    void OnText(const char* role, const char* text);

    void Spoken(const int16_t* pcm, size_t samples, int rate);  // sound on its way to the speaker
    void Heard(const int16_t* pcm, size_t samples);             // sound from the microphone

private:
    // Everything that is drawn, in pixels of the full-size face. Each frame moves "now" towards "goal".
    struct Pose {
        float eye_w = 54, eye_h = 76;
        float open = 1;         // 1 open, 0 closed
        float lid = 0;          // upper lid, part of the eye that it hides
        float tilt = 0;         // upper lid: + angry, - sad
        float cheek = 0;        // lower lid pushed up by a smile
        float uneven = 0;       // one eye smaller than the other
        float look_x = 0, look_y = 0;
        float mouth_w = 34, mouth_open = 0, smile = 9, mouth_x = 0;
        float blush = 0;
        float scale = 1, shift = 0;
    };
    struct Canvas {
        lv_obj_t* obj = nullptr;
        uint8_t* data = nullptr;
        int w = 0, h = 0, stride = 0;  // stride in bytes
        float drawn[12] = {};
        bool fresh = true;
    };

    static void OnTimer(lv_timer_t* timer);
    bool AddCanvas(lv_obj_t* parent, Canvas& canvas, int w, int h, lv_color_format_t format);
    void Step();
    void PickGoal(uint32_t now, float voice, float shape);
    void Blink(uint32_t now);
    void Look(uint32_t now);
    void Voice(uint32_t now, float& level, float& shape);
    bool Changed(Canvas& canvas, const float (&values)[12]);
    void DrawEye(Canvas& canvas, int side);
    void DrawMouth();

    lv_obj_t* const* caption_ = nullptr;
    Canvas eyes_[2], mouth_;
    uint8_t* line_ = nullptr;  // the lips, before they are colored
    lv_obj_t* cheeks_[2] = {};
    lv_obj_t* sleep_label_ = nullptr;
    Pose now_, goal_;
    int emotion_ = 0;
    uint32_t emotion_at_ = 0, active_at_ = 0, asked_at_ = 0;
    uint32_t next_blink_ = 0, blink_at_ = 0, next_look_ = 0;
    bool asked_ = false, double_blink_ = false;
    float look_x_ = 0, look_y_ = 0, blink_ = 1;
    int last_state_ = -1, sleep_step_ = -1;
    uint32_t random_ = 2463534242u;
    uint32_t Random(uint32_t from, uint32_t to);

    // Loudness of the next second of speech, one slot for each 20 ms.
    static constexpr int kSlotMs = 20, kSlots = 64;
    std::atomic<uint32_t> slots_[kSlots] = {};
    std::atomic<uint32_t> heard_{0};  // time in ms << 8 | level
    int64_t play_end_ = 0;
    float peak_db_ = 66;
};
