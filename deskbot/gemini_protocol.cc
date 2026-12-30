#include "gemini_protocol.h"

#include <algorithm>
#include <cJSON.h>
#include <cstring>
#include <ctime>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <mbedtls/base64.h>

#include "application.h"
#include "assets/lang_config.h"
#include "board.h"
#include "display.h"
#include "mcp_server.h"
#include "web_tools.h"

#define TAG "Gemini"

namespace {
constexpr int64_t kSecond = 1000 * 1000;
constexpr int64_t kIdleClose = 20 * kSecond;      // silence before the conversation is closed
constexpr int64_t kNoAnswer = 25 * kSecond;       // no answer to a question: use xiaozhi
constexpr int64_t kBlockQuota = 30 * 60 * kSecond;
constexpr int64_t kBlockNetwork = 60 * kSecond;
constexpr int64_t kHistoryLife = 30 * 60 * kSecond;
constexpr size_t kInboxLimit = 2 * 1024 * 1024;
constexpr size_t kSoundLimit = 512 * 1024;
constexpr size_t kPacketBytes = 24000 / 1000 * 60 * 2;  // 60 ms, 24 kHz, 16 bit
constexpr size_t kLineLimit = 110;
constexpr const char* kSearchTool = "self.web.search";

const char* const kRole =
    "نتا مساعد صوتي مغربي فوق المكتب. هضر غير بالدارجة المغربية ديال كل نهار، بحال شي واحد من كازا، "
    "بالنطق المغربي. ما تهضرش بالفصحى ولا بالمصرية ولا بالخليجية. كون قريب وخفيف، وجاوب بجمل قصار: "
    "جوج ولا تلاتة، إلا إلا طلب منك المستخدم التفاصيل. الكلام ديالك كيتقال بالصوت، ما تستعملش الرموز ولا اللوائح.\n"
    "إلا كان الجواب يقدر يتبدل مع الوقت (أخبار، ماتشات، أثمنة، طقس، قوانين) ولا ما كنتيش متأكد، قلب "
    "فالإنترنت قبل ما تجاوب، وما تخترعش.\n"
    "إلا طلب منك المستخدم تفكرو بشي حاجة، خاصك تستعمل الأداة ديال التذكيرات، وما تقولش بلي تسجلات حتى "
    "تنجح الأداة.\n";

using Json = std::unique_ptr<cJSON, decltype(&cJSON_Delete)>;

int64_t NowUs() { return esp_timer_get_time(); }

const cJSON* Get(const cJSON* object, const char* key) { return cJSON_GetObjectItem(object, key); }

std::string Str(const cJSON* object, const char* key) {
    const cJSON* value = Get(object, key);
    return cJSON_IsString(value) ? value->valuestring : "";
}

std::string Print(const cJSON* json) {
    char* raw = cJSON_PrintUnformatted(json);
    std::string text = raw != nullptr ? raw : "";
    cJSON_free(raw);
    return text;
}

bool EndsSentence(const std::string& text) {
    for (const char* mark : {".", "!", "?", "؟", "\n"}) {
        if (text.ends_with(mark)) {
            return true;
        }
    }
    return false;
}

// Shorten without cutting a letter in half: Google refuses broken UTF-8.
std::string Clip(std::string text, size_t limit) {
    if (text.size() > limit) {
        while (limit > 0 && (static_cast<unsigned char>(text[limit]) & 0xC0) == 0x80) {
            limit--;
        }
        text.resize(limit);
    }
    return text;
}

std::string TextInput(const std::string& text) {
    Json root(cJSON_CreateObject(), cJSON_Delete);
    cJSON* input = cJSON_AddObjectToObject(root.get(), "realtimeInput");
    cJSON_AddStringToObject(input, "text", text.c_str());
    return Print(root.get());
}

// Gemini accepts only a part of JSON schema, and no empty "properties".
cJSON* Parameters(const cJSON* schema) {
    const cJSON* properties = Get(schema, "properties");
    if (!cJSON_IsObject(properties) || cJSON_GetArraySize(properties) == 0) {
        return nullptr;
    }
    cJSON* out = cJSON_CreateObject();
    cJSON_AddStringToObject(out, "type", "object");
    cJSON* list = cJSON_AddObjectToObject(out, "properties");
    const cJSON* property = nullptr;
    cJSON_ArrayForEach(property, properties) {
        cJSON* item = cJSON_AddObjectToObject(list, property->string);
        cJSON_AddStringToObject(item, "type", Str(property, "type").c_str());
        for (const char* key : {"minimum", "maximum"}) {
            if (cJSON_IsNumber(Get(property, key))) {
                cJSON_AddNumberToObject(item, key, Get(property, key)->valuedouble);
            }
        }
    }
    const cJSON* required = Get(schema, "required");
    if (cJSON_IsArray(required) && cJSON_GetArraySize(required) > 0) {
        cJSON_AddItemToObject(out, "required", cJSON_Duplicate(required, true));
    }
    return out;
}

AudioService& Audio() { return Application::GetInstance().GetAudioService(); }
}  // namespace

std::unique_ptr<Protocol> WrapWithGemini(std::unique_ptr<Protocol> inner) {
    return std::make_unique<GeminiProtocol>(std::move(inner));
}

GeminiProtocol::GeminiProtocol(std::unique_ptr<Protocol> inner) : inner_(std::move(inner)) {}

GeminiProtocol::~GeminiProtocol() {
    *alive_ = false;
    stop_ = true;
    active_ = false;
    DropSocket();
    while (!worker_done_) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

bool GeminiProtocol::Start() {
    inner_->OnConnected([this]() {
        if (on_connected_) {
            on_connected_();
        }
    });
    inner_->OnDisconnected([this]() {
        if (on_disconnected_) {
            on_disconnected_();
        }
    });
    inner_->OnNetworkError([this](const std::string& message) {
        if (!using_gemini_ && on_network_error_) {
            on_network_error_(message);
        }
    });
    inner_->OnIncomingAudio([this](std::unique_ptr<AudioStreamPacket> packet) {
        if (!using_gemini_ && on_incoming_audio_) {
            on_incoming_audio_(std::move(packet));
        }
    });
    inner_->OnAudioChannelOpened([this]() {
        server_sample_rate_ = inner_->server_sample_rate();
        server_frame_duration_ = inner_->server_frame_duration();
        if (on_audio_channel_opened_) {
            on_audio_channel_opened_();
        }
    });
    inner_->OnAudioChannelClosed([this]() {
        if (!using_gemini_ && on_audio_channel_closed_) {
            on_audio_channel_closed_();
        }
    });
    inner_->OnIncomingJson([this](const cJSON* root) {
        std::string type = Str(root, "type");
        bool speech = type == "tts" || type == "stt" || type == "llm";
        if (!(using_gemini_ && speech) && on_incoming_json_) {
            on_incoming_json_(root);
        }
    });

    worker_done_ = false;
    if (xTaskCreate(
            [](void* arg) {
                static_cast<GeminiProtocol*>(arg)->Worker();
                vTaskDelete(nullptr);
            },
            "gemini", 6144, this, 3, nullptr) != pdPASS) {
        ESP_LOGE(TAG, "No memory for the worker, only xiaozhi will be used");
        worker_done_ = true;
    }
    return inner_->Start();
}

// ---------- Main task ----------
bool GeminiProtocol::OpenAudioChannel() {
    std::string key = GeminiKey();
    if (!key.empty() && !worker_done_ && NowUs() >= blocked_until_) {
        auto result = Connect(key, level_);
        if (result == Result::kRefused && level_ == 0) {
            // Perhaps this model does not take Google Search together with our tools.
            result = Connect(key, 1);
            if (result == Result::kOk) {
                level_ = 1;
            }
        }
        if (result == Result::kOk) {
            Board::GetInstance().GetDisplay()->ShowNotification("Gemini", 3000);
            if (on_audio_channel_opened_) {
                on_audio_channel_opened_();
            }
            return true;
        }
        blocked_until_ = NowUs() + (result == Result::kRefused ? kBlockQuota : kBlockNetwork);
        ESP_LOGW(TAG, "Not available now, using xiaozhi");
    }
    Board::GetInstance().GetDisplay()->ShowNotification("Xiaozhi", 3000);
    return inner_->OpenAudioChannel();
}

GeminiProtocol::Result GeminiProtocol::Connect(const std::string& key, int level) {
    DropSocket();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        inbox_.clear();
        inbox_bytes_ = 0;
    }
    epoch_++;
    ready_ = false;
    remote_closed_ = false;
    closing_ = false;
    abort_ = false;
    awaiting_ = false;
    last_prompt_.clear();
    last_activity_ = NowUs();
    server_sample_rate_ = 24000;
    server_frame_duration_ = 60;

    auto give_up = [this](Result result) {
        DropSocket();
        active_ = false;
        using_gemini_ = false;
        return result;
    };

    socket_ = Board::GetInstance().GetNetwork()->CreateWebSocket(4);
    if (!socket_) {
        return give_up(Result::kNoConnection);
    }
    // The receive task has a small stack: only store the message here.
    socket_->OnData([this](const char* data, size_t size, bool) {
        while (!closing_) {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (inbox_bytes_ < kInboxLimit) {
                    inbox_.emplace_back(data, size);
                    inbox_bytes_ += size;
                    return;
                }
            }
            vTaskDelay(pdMS_TO_TICKS(20));  // Gemini talks faster than the speaker
        }
    });
    socket_->OnDisconnected([this]() { remote_closed_ = true; });

    using_gemini_ = true;
    active_ = true;
    std::string url = "wss://generativelanguage.googleapis.com/ws/"
                      "google.ai.generativelanguage.v1beta.GenerativeService.BidiGenerateContent?key=";
    int64_t start = NowUs();
    if (!socket_->Connect((url + key).c_str())) {
        ESP_LOGE(TAG, "No connection");
        return give_up(Result::kNoConnection);
    }
    if (!socket_->Send(SetupMessage(level))) {
        return give_up(Result::kNoConnection);
    }
    while (!ready_ && !remote_closed_ && NowUs() - start < 10 * kSecond) {
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    if (!ready_) {
        ESP_LOGE(TAG, "Setup level %d refused (closed: %d)", level, static_cast<int>(remote_closed_));
        return give_up(Result::kRefused);
    }
    last_activity_ = NowUs();
    Audio().SetRawUplink(true);
    ESP_LOGI(TAG, "Ready, level %d, %d ms", level, static_cast<int>((NowUs() - start) / 1000));
    return Result::kOk;
}

std::string GeminiProtocol::SetupMessage(int level) {
    Json root(cJSON_CreateObject(), cJSON_Delete);
    cJSON* setup = cJSON_AddObjectToObject(root.get(), "setup");
    cJSON_AddStringToObject(setup, "model", "models/gemini-live-1");
    cJSON* config = cJSON_AddObjectToObject(setup, "generationConfig");
    cJSON* modalities = cJSON_AddArrayToObject(config, "responseModalities");
    cJSON_AddItemToArray(modalities, cJSON_CreateString("AUDIO"));
    cJSON* voice = cJSON_AddObjectToObject(cJSON_AddObjectToObject(config, "speechConfig"), "voiceConfig");
    cJSON_AddStringToObject(cJSON_AddObjectToObject(voice, "prebuiltVoiceConfig"), "voiceName",
                            GeminiVoice().c_str());
    cJSON_AddObjectToObject(setup, "inputAudioTranscription");
    cJSON_AddObjectToObject(setup, "outputAudioTranscription");

    std::string role = kRole;
    time_t now = time(nullptr);
    struct tm tm;
    gmtime_r(&now, &tm);  // the firmware keeps local time in the system clock
    char text[64];
    strftime(text, sizeof(text), "%A %Y-%m-%d %H:%M", &tm);
    role += std::string("الوقت دابا فالمغرب: ") + text + "\n";
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!history_.empty() && NowUs() - history_time_ < kHistoryLife) {
            role += "آخر ما تقال بيناتكم قبل شوية:\n";
            for (const auto& line : history_) {
                role += line + "\n";
            }
        }
    }
    cJSON* parts = cJSON_AddArrayToObject(cJSON_AddObjectToObject(setup, "systemInstruction"), "parts");
    cJSON* part = cJSON_CreateObject();
    cJSON_AddStringToObject(part, "text", role.c_str());
    cJSON_AddItemToArray(parts, part);

    cJSON* tools = cJSON_AddArrayToObject(setup, "tools");
    if (level == 0) {
        cJSON* search = cJSON_CreateObject();
        cJSON_AddObjectToObject(search, "googleSearch");
        cJSON_AddItemToArray(tools, search);
    }
    cJSON* holder = cJSON_CreateObject();
    cJSON* functions = cJSON_AddArrayToObject(holder, "functionDeclarations");
    tool_names_.clear();
    std::string cursor;
    for (int page = 0; page < 8; page++) {
        std::string request = "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/list\",\"params\":{\"cursor\":\"" +
                              cursor + "\"}}";
        std::string reply;
        McpServer::GetInstance().ParseMessage(request, [&reply](const std::string& r) { reply = r; });
        Json list(cJSON_Parse(reply.c_str()), cJSON_Delete);
        const cJSON* result = Get(list.get(), "result");
        const cJSON* tool = nullptr;
        cJSON_ArrayForEach(tool, Get(result, "tools")) {
            std::string real = Str(tool, "name");
            if (level == 0 && real == kSearchTool) {
                continue;  // Google Search is built in
            }
            std::string name = real;
            std::replace(name.begin(), name.end(), '.', '_');
            tool_names_.emplace_back(name, real);
            cJSON* function = cJSON_CreateObject();
            cJSON_AddStringToObject(function, "name", name.c_str());
            cJSON_AddStringToObject(function, "description", Str(tool, "description").c_str());
            if (cJSON* parameters = Parameters(Get(tool, "inputSchema")); parameters != nullptr) {
                cJSON_AddItemToObject(function, "parameters", parameters);
            }
            cJSON_AddItemToArray(functions, function);
        }
        cursor = Str(result, "nextCursor");
        if (cursor.empty()) {
            break;
        }
    }
    cJSON_AddItemToArray(tools, holder);
    return Print(root.get());
}

void GeminiProtocol::DropSocket() {
    closing_ = true;
    socket_.reset();  // waits for the receive task
}

void GeminiProtocol::CloseAudioChannel(bool send_goodbye) {
    if (!using_gemini_) {
        inner_->CloseAudioChannel(send_goodbye);
        return;
    }
    active_ = false;
    ready_ = false;
    epoch_++;
    DropSocket();
    Audio().SetRawUplink(false);
    using_gemini_ = false;
    if (on_audio_channel_closed_) {
        on_audio_channel_closed_();
    }
}

bool GeminiProtocol::IsAudioChannelOpened() const {
    return using_gemini_ ? ready_ && !remote_closed_ : inner_->IsAudioChannelOpened();
}

bool GeminiProtocol::SendAudio(std::unique_ptr<AudioStreamPacket> packet) {
    if (packet->pcm != using_gemini_) {
        return true;  // recorded just before the switch between the two
    }
    if (!using_gemini_) {
        return inner_->SendAudio(std::move(packet));
    }
    if (!ready_ || remote_closed_ || !socket_) {
        return false;
    }
    static const std::string kHead =
        "{\"realtimeInput\":{\"audio\":{\"mimeType\":\"audio/pcm;rate=16000\",\"data\":\"";
    size_t room = (packet->payload.size() + 2) / 3 * 4 + 1;
    size_t written = 0;
    std::string message = kHead;
    message.resize(kHead.size() + room);
    if (mbedtls_base64_encode(reinterpret_cast<unsigned char*>(message.data() + kHead.size()), room, &written,
                              packet->payload.data(), packet->payload.size()) != 0) {
        return true;
    }
    message.resize(kHead.size() + written);
    message += "\"}}}";
    return socket_->Send(message);
}

void GeminiProtocol::SendWakeWordDetected(const std::string& wake_word) {
    if (!using_gemini_) {
        inner_->SendWakeWordDetected(wake_word);
        return;
    }
    if (wake_word.size() <= 24) {
        cue_ = true;  // "Jarvis": a short sound, then listen
        return;
    }
    last_prompt_ = wake_word;  // a reminder to say aloud
    awaiting_ = true;
    last_activity_ = NowUs();
    socket_->Send(TextInput(wake_word));
}

void GeminiProtocol::SendStartListening(ListeningMode mode) {
    if (!using_gemini_) {
        inner_->SendStartListening(mode);
        return;
    }
    last_activity_ = NowUs();
    if (cue_) {
        cue_ = false;
        // later, because the caller clears the speaker queue after this call
        Application::GetInstance().Schedule(
            []() { Application::GetInstance().PlaySound(Lang::Sounds::OGG_POPUP); });
    }
}

void GeminiProtocol::SendStopListening() {
    if (!using_gemini_) {
        inner_->SendStopListening();
    } else if (socket_) {
        socket_->Send("{\"realtimeInput\":{\"audioStreamEnd\":true}}");
    }
}

void GeminiProtocol::SendAbortSpeaking(AbortReason reason) {
    if (!using_gemini_) {
        inner_->SendAbortSpeaking(reason);
    } else {
        abort_ = true;
    }
}

// These answers belong to the xiaozhi server; Gemini gets its own in RunTools().
void GeminiProtocol::SendMcpMessage(const std::string& message) { inner_->SendMcpMessage(message); }

bool GeminiProtocol::SendText(const std::string&) { return false; }

void GeminiProtocol::RunTools(const std::string& message) {
    Json root(cJSON_Parse(message.c_str()), cJSON_Delete);
    const cJSON* calls = Get(Get(root.get(), "toolCall"), "functionCalls");
    int count = cJSON_GetArraySize(calls);
    if (count == 0) {
        return;
    }
    auto responses = std::shared_ptr<cJSON>(cJSON_CreateArray(), cJSON_Delete);
    uint32_t epoch = epoch_;
    const cJSON* call = nullptr;
    cJSON_ArrayForEach(call, calls) {
        std::string name = Str(call, "name");
        std::string id = Str(call, "id");
        std::string real = name;
        for (const auto& pair : tool_names_) {
            if (pair.first == name) {
                real = pair.second;
            }
        }
        ESP_LOGI(TAG, "Tool %s", real.c_str());
        Json request(cJSON_CreateObject(), cJSON_Delete);
        cJSON_AddStringToObject(request.get(), "jsonrpc", "2.0");
        cJSON_AddNumberToObject(request.get(), "id", 1);
        cJSON_AddStringToObject(request.get(), "method", "tools/call");
        cJSON* params = cJSON_AddObjectToObject(request.get(), "params");
        cJSON_AddStringToObject(params, "name", real.c_str());
        const cJSON* args = Get(call, "args");
        cJSON_AddItemToObject(params, "arguments",
                              cJSON_IsObject(args) ? cJSON_Duplicate(args, true) : cJSON_CreateObject());
        McpServer::GetInstance().ParseMessage(
            request.get(), [this, alive = alive_, epoch, count, responses, name, id](const std::string& reply) {
                if (!*alive || epoch != epoch_) {
                    return;
                }
                Json answer(cJSON_Parse(reply.c_str()), cJSON_Delete);
                std::string text = Str(cJSON_GetArrayItem(Get(Get(answer.get(), "result"), "content"), 0), "text");
                if (text.empty()) {
                    text = "Error: " + Str(Get(answer.get(), "error"), "message");
                }
                cJSON* item = cJSON_CreateObject();
                cJSON_AddStringToObject(item, "id", id.c_str());
                cJSON_AddStringToObject(item, "name", name.c_str());
                cJSON_AddStringToObject(cJSON_AddObjectToObject(item, "response"), "result", text.c_str());
                cJSON_AddItemToArray(responses.get(), item);
                if (cJSON_GetArraySize(responses.get()) == count) {
                    SendToolResults(responses.get());
                }
            });
    }
}

void GeminiProtocol::SendToolResults(const cJSON* responses) {
    Json root(cJSON_CreateObject(), cJSON_Delete);
    cJSON* holder = cJSON_AddObjectToObject(root.get(), "toolResponse");
    cJSON_AddItemToObject(holder, "functionResponses", cJSON_Duplicate(responses, true));
    last_activity_ = NowUs();
    if (socket_) {
        socket_->Send(Print(root.get()));
    }
}

void GeminiProtocol::Finish(bool failed, bool first) {
    std::string prompt = first ? last_prompt_ : "";
    CloseAudioChannel();
    if (!failed) {
        return;
    }
    // Ask xiaozhi instead, once the application is idle again.
    ESP_LOGW(TAG, "No answer, changing to xiaozhi");
    blocked_until_ = NowUs() + kBlockQuota;
    Application::GetInstance().Schedule([prompt]() {
        auto& app = Application::GetInstance();
        if (app.GetDeviceState() != kDeviceStateIdle) {
            return;
        }
        if (prompt.empty()) {
            app.ToggleChatState();
        } else {
            app.WakeWordInvoke(prompt);
        }
    });
}

// ---------- Worker task ----------
void GeminiProtocol::Later(std::function<void()> action) {
    Application::GetInstance().Schedule(
        [this, alive = alive_, epoch = worker_epoch_, action = std::move(action)]() {
            if (*alive && active_ && epoch == epoch_) {
                action();
            }
        });
}

void GeminiProtocol::Post(const char* type, const char* state, const std::string& text) {
    Json root(cJSON_CreateObject(), cJSON_Delete);
    cJSON_AddStringToObject(root.get(), "type", type);
    if (state != nullptr) {
        cJSON_AddStringToObject(root.get(), "state", state);
    }
    if (!text.empty()) {
        cJSON_AddStringToObject(root.get(), "text", text.c_str());
    }
    std::shared_ptr<cJSON> shared(root.release(), cJSON_Delete);
    Later([this, shared]() {
        if (on_incoming_json_) {
            on_incoming_json_(shared.get());
        }
    });
}

void GeminiProtocol::ResetTurn() {
    sound_.clear();
    sound_from_ = received_ = played_ = 0;
    captions_.clear();
    line_.clear();
    answer_.clear();
    turn_done_ = false;
}

void GeminiProtocol::Worker() {
    while (!stop_) {
        if (!active_) {
            if (!sound_.empty()) {
                std::vector<uint8_t>().swap(sound_);
            }
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }
        if (worker_epoch_ != epoch_) {
            worker_epoch_ = epoch_;
            ResetTurn();
            heard_.clear();
            speaking_ = dropping_ = finishing_ = false;
            answers_ = 0;
        }
        if (abort_.exchange(false)) {
            dropping_ = !turn_done_;
            if (speaking_) {
                Audio().ResetDecoder();
                EndSpeaking();
            }
        }
        while (active_ && sound_.size() - sound_from_ < kSoundLimit) {
            std::string message;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (inbox_.empty()) {
                    break;
                }
                message = std::move(inbox_.front());
                inbox_.pop_front();
                inbox_bytes_ -= message.size();
            }
            Handle(message);
        }
        if (speaking_) {
            Play();
        }
        if (ready_ && !finishing_) {
            CheckTimers();
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    worker_done_ = true;
}

void GeminiProtocol::Handle(const std::string& message) {
    Json root(cJSON_ParseWithLength(message.data(), message.size()), cJSON_Delete);
    if (cJSON_HasObjectItem(root.get(), "setupComplete")) {
        ready_ = true;
        return;
    }
    if (cJSON_HasObjectItem(root.get(), "toolCall")) {
        last_activity_ = NowUs();
        Later([this, message]() { RunTools(message); });
        return;
    }
    const cJSON* content = Get(root.get(), "serverContent");
    if (content == nullptr) {
        return;
    }

    std::string heard = Str(Get(content, "inputTranscription"), "text");
    if (!heard.empty()) {
        if (!speaking_) {  // the text can also arrive after the answer has started
            if (heard_.empty()) {
                ResetTurn();
            }
            awaiting_ = true;
            Post("stt", nullptr, heard_ + heard);
        }
        heard_ += heard;
        last_activity_ = NowUs();
    }
    if (cJSON_IsTrue(Get(content, "interrupted"))) {
        dropping_ = false;
        if (speaking_) {
            Audio().ResetDecoder();
            EndSpeaking();
        }
        ResetTurn();
    }

    const cJSON* part = nullptr;
    cJSON_ArrayForEach(part, Get(Get(content, "modelTurn"), "parts")) {
        const cJSON* data = Get(Get(part, "inlineData"), "data");
        if (!cJSON_IsString(data) || dropping_) {
            continue;
        }
        if (!speaking_) {
            speaking_ = true;
            turn_done_ = false;
            speaking_since_ = NowUs();
            app_speaking_since_ = 0;
            answers_++;
            Post("tts", "start", "");
        }
        awaiting_ = false;
        size_t length = strlen(data->valuestring);
        size_t old = sound_.size();
        size_t written = 0;
        sound_.resize(old + length / 4 * 3 + 3);
        if (mbedtls_base64_decode(sound_.data() + old, sound_.size() - old, &written,
                                  reinterpret_cast<const unsigned char*>(data->valuestring), length) != 0) {
            written = 0;
        }
        sound_.resize(old + written);
        received_ += written;
        last_sound_ = last_activity_ = NowUs();
    }

    std::string said = Str(Get(content, "outputTranscription"), "text");
    if (!said.empty() && !dropping_) {
        captions_.push_back({received_, said});
        answer_ += said;
    }
    if (cJSON_IsTrue(Get(content, "generationComplete")) || cJSON_IsTrue(Get(content, "turnComplete"))) {
        turn_done_ = true;
        dropping_ = false;
    }
}

void GeminiProtocol::Play() {
    int64_t now = NowUs();
    // Entering the speaking state clears the speaker queue, so wait until that has happened.
    if (Application::GetInstance().GetDeviceState() != kDeviceStateSpeaking) {
        app_speaking_since_ = 0;
        if (now - speaking_since_ > 5 * kSecond) {
            dropping_ = !turn_done_;
            EndSpeaking();
        }
        return;
    }
    if (app_speaking_since_ == 0) {
        app_speaking_since_ = now;
    }
    if (now - app_speaking_since_ < 200 * 1000) {
        return;
    }
    speaking_since_ = now;

    for (int i = 0; i < 4 && !abort_ && active_; i++) {
        size_t left = sound_.size() - sound_from_;
        if (left == 0 || (left < kPacketBytes && !turn_done_)) {
            break;
        }
        size_t take = std::min(left, kPacketBytes);
        auto packet = std::make_unique<AudioStreamPacket>();
        packet->pcm = true;
        packet->sample_rate = 24000;
        packet->frame_duration = 60;
        packet->payload.assign(sound_.begin() + sound_from_, sound_.begin() + sound_from_ + take);
        packet->payload.resize(kPacketBytes);
        sound_from_ += take;
        played_ += take;
        while (!captions_.empty() && captions_.front().at <= played_ + kPacketBytes) {
            if (EndsSentence(line_) || line_.size() > kLineLimit) {
                line_.clear();
            }
            line_ += captions_.front().text;
            captions_.pop_front();
            Post("tts", "sentence_start", line_);
        }
        Audio().PushPacketToDecodeQueue(std::move(packet), true);  // waits while the queue is full
        last_activity_ = NowUs();
    }
    if (sound_from_ > 256 * 1024) {
        sound_.erase(sound_.begin(), sound_.begin() + sound_from_);
        sound_from_ = 0;
    }
    bool empty = sound_.size() == sound_from_;
    if (empty && (turn_done_ || remote_closed_ || now - last_sound_ > kNoAnswer)) {
        EndSpeaking();
    }
}

void GeminiProtocol::EndSpeaking() {
    speaking_ = false;
    awaiting_ = false;
    last_activity_ = NowUs();
    if (!answer_.empty()) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!heard_.empty()) {
            history_.push_back("المستخدم: " + Clip(heard_, 300));
        }
        history_.push_back("نتا: " + Clip(answer_, 500));
        while (history_.size() > 8) {
            history_.pop_front();
        }
        history_time_ = NowUs();
    }
    heard_.clear();
    ResetTurn();
    turn_done_ = true;
    Post("tts", "stop", "");
}

void GeminiProtocol::CheckTimers() {
    if (speaking_) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!inbox_.empty()) {
            return;
        }
    }
    int64_t quiet = NowUs() - last_activity_;
    bool finish = remote_closed_ || quiet > (awaiting_ ? kNoAnswer : kIdleClose);
    if (!finish) {
        return;
    }
    bool failed = answers_ == 0 ? awaiting_ || remote_closed_ : awaiting_ && remote_closed_;
    ESP_LOGI(TAG, "Ending: closed by Google %d, failed %d", static_cast<int>(remote_closed_),
             static_cast<int>(failed));
    finishing_ = true;
    Later([this, failed, first = answers_ == 0]() { Finish(failed, first); });
}
