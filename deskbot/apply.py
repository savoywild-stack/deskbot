"""Add the deskbot reminders to the official xiaozhi-esp32 v2.5.0 source."""
import json
import shutil
import sys
from pathlib import Path

here, src = Path(__file__).resolve().parent, Path(sys.argv[1])
NAME = "freenove-esp32s3-display-2.8-lcd"
board_file = next((src / "main/boards").rglob(NAME + ".cc"))
board = board_file.parent


def swap(path, old, new):
    text = path.read_text(encoding="utf-8")
    if text.count(old) != 1:
        sys.exit(f"{path}: expected exactly one '{old}', found {text.count(old)}")
    path.write_text(text.replace(old, new), encoding="utf-8")


for name in ("reminder.h", "reminder.cc", "deskbot_arabic_font.c", "web_tools.h", "web_tools.cc",
             "gemini_protocol.h", "gemini_protocol.cc",
             "face.h", "face.cc"):
    shutil.copy(here / name, board / name)
swap(board_file, '#include "mcp_server.h"\n', '#include "mcp_server.h"\n#include "reminder.h"\n#include "web_tools.h"\n')
swap(board_file, "    void InitializeTools() {\n    }", "    void InitializeTools() {\n        Reminder::GetInstance().Start();\n        RegisterWebTools();\n    }")
# a long touch opens the Wi-Fi setup: make it harder to do by accident
swap(board_file, "press > 3000", "press > 8000")
# the official update would erase the reminders feature
swap(src / "main/application.cc", "if (ota_->HasNewVersion()) {", "if (false && ota_->HasNewVersion()) {")

# --- Gemini speaks first, xiaozhi is the reserve ---
app = src / "main/application.cc"
swap(app, "    protocol_->OnConnected([this]() { DismissAlert(); });",
     "    protocol_ = WrapWithGemini(std::move(protocol_));\n    protocol_->OnConnected([this]() { DismissAlert(); });")
swap(app, "void Application::InitializeProtocol() {",
     "std::unique_ptr<Protocol> WrapWithGemini(std::unique_ptr<Protocol> inner);\n\nvoid Application::InitializeProtocol() {")
swap(src / "main/protocols/protocol.h", "    std::vector<uint8_t> payload;\n};",
     "    std::vector<uint8_t> payload;\n    bool pcm = false;  // payload is plain 16 bit sound, not Opus\n};")
service = src / "main/audio/audio_service"
swap(service.with_suffix(".h"), "    void ResetDecoder();\n",
     "    void ResetDecoder();\n    void SetRawUplink(bool raw) { raw_uplink_ = raw; }\n")
swap(service.with_suffix(".h"), "    std::atomic<bool> service_stopped_{true};\n",
     "    std::atomic<bool> service_stopped_{true};\n    std::atomic<bool> raw_uplink_{false};\n")
swap(service.with_suffix(".cc"), "            bool decoded = false;\n            if (opus_decoder_ != nullptr) {",
     "            bool decoded = false;\n            if (packet->pcm) {\n"
     "                task.pcm.resize(packet->payload.size() / sizeof(int16_t));\n"
     "                memcpy(task.pcm.data(), packet->payload.data(), task.pcm.size() * sizeof(int16_t));\n"
     "                decoded = true;\n            } else if (opus_decoder_ != nullptr) {")
swap(service.with_suffix(".cc"), "            if (opus_encoder_ != nullptr && task.pcm.size() == encoder_frame_size_) {",
     "            if (raw_uplink_ && task.type == kAudioTaskTypeEncodeToSendQueue) {\n"
     "                packet->pcm = true;\n"
     "                auto* bytes = reinterpret_cast<const uint8_t*>(task.pcm.data());\n"
     "                packet->payload.assign(bytes, bytes + task.pcm.size() * sizeof(int16_t));\n"
     "                {\n                    std::lock_guard<std::mutex> lock2(audio_queue_mutex_);\n"
     "                    if (audio_send_queue_.size() >= MAX_SEND_PACKETS_IN_QUEUE) {\n"
     "                        audio_send_queue_.pop_front();\n                    }\n"
     "                    audio_send_queue_.push_back(std::move(packet));\n                }\n"
     "                if (callbacks_.on_send_queue_available) {\n"
     "                    callbacks_.on_send_queue_available();\n                }\n"
     "            } else if (opus_encoder_ != nullptr && task.pcm.size() == encoder_frame_size_) {")

# --- Arabic on the screen: right to left, joined letters, more than one line ---
cfg = board / "config.json"
data = json.loads(cfg.read_text(encoding="utf-8"))
data["builds"][0]["sdkconfig_append"] = ["CONFIG_LV_USE_BIDI=y", "CONFIG_LV_USE_ARABIC_PERSIAN_CHARS=y",
                                         "CONFIG_ESP_MAIN_TASK_STACK_SIZE=12288"]
cfg.write_text(json.dumps(data, indent=4), encoding="utf-8")

ui = src / "main/display/lvgl_display"
FALLBACK = "font_.fallback = &deskbot_arabic_font;"
swap(ui / "lvgl_font.h", "class LvglFont {", 'extern "C" const lv_font_t deskbot_arabic_font;\n\nclass LvglFont {')
swap(ui / "lvgl_font.h", ": font_(*font) {}", ": font_(*font) { " + FALLBACK + " }")
swap(ui / "lvgl_font.cc", "    font_ = cbin_font_create(static_cast<uint8_t*>(data));\n",
     "    font_ = cbin_font_create(static_cast<uint8_t*>(data));\n"
     "    if (font_ != nullptr) {\n        font_->fallback = &deskbot_arabic_font;\n    }\n")
swap(ui / "dynamic_glyph_cache.cc", '#include "dynamic_glyph_cache.h"\n',
     '#include "dynamic_glyph_cache.h"\n#include "lvgl_font.h"\n')
swap(ui / "dynamic_glyph_cache.cc", "font_.fallback = nullptr;", FALLBACK)

lcd = src / "main/display/lcd_display.cc"
text = lcd.read_text(encoding="utf-8")
line = "    lv_obj_set_style_text_font(screen, text_font, 0);\n"
if text.count(line) != 3:
    sys.exit("lcd_display.cc changed")
# ':' '.' and '/' are left out of the neutral characters so that 09:30 is not turned into 30:09
text = text.replace(line, line + "    lv_obj_set_style_base_dir(screen, LV_BASE_DIR_AUTO, 0);\n"
                    "    lv_bidi_set_custom_neutrals_static(\" \\t\\n\\r,;'\\\"`!?%\\\\-=()[]{}<>@#&$|\");\n")
first = text.index("#define TAG")
text = text[:first] + 'extern "C" void lv_bidi_set_custom_neutrals_static(const char* neutrals);\n\n' + text[first:]
lcd.write_text(text, encoding="utf-8")
swap(src / "main/Kconfig.projbuild", "    depends on USE_DEFAULT_MESSAGE_STYLE\n    default n\n",
     "    depends on USE_DEFAULT_MESSAGE_STYLE\n    default y\n")

# --- the moving face ---
swap(lcd, '#include "lcd_display.h"\n', f'#include "lcd_display.h"\n#include "../boards/{board.relative_to(src / "main/boards").as_posix()}/face.h"\n')
swap(lcd, "    lv_obj_center(emoji_image_);\n    lv_obj_add_flag(emoji_image_, LV_OBJ_FLAG_HIDDEN);\n\n    /* Middle layer",
     "    lv_obj_center(emoji_image_);\n    lv_obj_add_flag(emoji_image_, LV_OBJ_FLAG_HIDDEN);\n"
     "    lv_obj_add_flag(emoji_label_, LV_OBJ_FLAG_HIDDEN);\n"
     "    DeskbotFace::GetInstance().Create(emoji_box_, &bottom_bar_);\n\n    /* Middle layer")
swap(lcd, "void LcdDisplay::SetEmotion(const char* emotion) {\n",
     "void LcdDisplay::SetEmotion(const char* emotion) {\n    {\n        DisplayLockGuard lock(this);\n"
     "        if (DeskbotFace::GetInstance().SetEmotion(emotion)) {\n            return;\n        }\n    }\n")
swap(lcd, "    lv_anim_delete(chat_message_label_, nullptr);\n",
     "    lv_anim_delete(chat_message_label_, nullptr);\n    DeskbotFace::GetInstance().OnText(role, content);\n")
swap(lcd, 'std::string theme_name = settings.GetString("theme", "light");', 'std::string theme_name = "dark";  // the face needs a black screen')
swap(src / "main/mcp_server.cc", "if (display && display->GetTheme() != nullptr) {",
     "if (false && display && display->GetTheme() != nullptr) {  // a white screen would spoil the face")
include = f'#include "../boards/{board.relative_to(src / "main/boards").as_posix()}/face.h"\n'
swap(service.with_suffix(".cc"), '#include "audio_service.h"\n', '#include "audio_service.h"\n' + include)
swap(service.with_suffix(".cc"), "        codec_->OutputData(task.pcm);\n",
     "        DeskbotFace::GetInstance().Spoken(task.pcm.data(), task.pcm.size(), codec_->output_sample_rate());\n"
     "        codec_->OutputData(task.pcm);\n")
swap(service.with_suffix(".cc"), "            packet->timestamp = task.timestamp;\n\n",
     "            packet->timestamp = task.timestamp;\n            if (task.type == kAudioTaskTypeEncodeToSendQueue) {\n"
     "                DeskbotFace::GetInstance().Heard(task.pcm.data(), task.pcm.size());\n            }\n\n")

# wake word "Jarvis" unless another one is given
swap(src / "scripts/build.py", "    args = parser.parse_args(cli_args)\n",
     "    args = parser.parse_args(cli_args)\n    if args.board and not args.wake_word:\n        args.wake_word = \"wn9_jarvis_tts\"\n")
print("board:", board.relative_to(src / "main/boards").as_posix())
