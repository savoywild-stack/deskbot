#pragma once

#include <atomic>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "protocol.h"
#include "web_socket.h"

// Talks to Gemini Live with the user's own free key. When Gemini cannot be used (no key, quota
// finished, error) every call goes to the original xiaozhi protocol for a while.
class GeminiProtocol : public Protocol {
public:
    explicit GeminiProtocol(std::unique_ptr<Protocol> inner);
    ~GeminiProtocol() override;

    bool Start() override;
    bool OpenAudioChannel() override;
    void CloseAudioChannel(bool send_goodbye = true) override;
    bool IsAudioChannelOpened() const override;
    bool SendAudio(std::unique_ptr<AudioStreamPacket> packet) override;
    void SendWakeWordDetected(const std::string& wake_word) override;
    void SendStartListening(ListeningMode mode) override;
    void SendStopListening() override;
    void SendAbortSpeaking(AbortReason reason) override;
    void SendMcpMessage(const std::string& message) override;

protected:
    bool SendText(const std::string& text) override;

private:
    enum class Result { kOk, kNoConnection, kRefused };
    struct Caption {
        size_t at;  // position in the sound of this answer, in bytes
        std::string text;
    };

    // Main task
    Result Connect(const std::string& key, int level);
    std::string SetupMessage(int level);
    void DropSocket();
    void RunTools(const std::string& message);
    void SendToolResults(const cJSON* responses);
    void Finish(bool failed, bool first);

    // Worker task
    void Worker();
    void ResetTurn();
    void Handle(const std::string& message);
    void Play();
    void CheckTimers();
    void EndSpeaking();
    void Post(const char* type, const char* state, const std::string& text);
    void Later(std::function<void()> action);

    std::unique_ptr<Protocol> inner_;
    std::unique_ptr<WebSocket> socket_;
    std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
    bool using_gemini_ = false;
    bool cue_ = false;
    int level_ = 0;
    int64_t blocked_until_ = 0;
    std::string last_prompt_;
    std::vector<std::pair<std::string, std::string>> tool_names_;  // Gemini name, real name

    std::atomic<bool> stop_{false};
    std::atomic<bool> worker_done_{true};
    std::atomic<bool> active_{false};
    std::atomic<bool> ready_{false};
    std::atomic<bool> closing_{false};
    std::atomic<bool> remote_closed_{false};
    std::atomic<bool> abort_{false};
    std::atomic<bool> awaiting_{false};
    std::atomic<uint32_t> epoch_{0};
    std::atomic<int64_t> last_activity_{0};

    std::mutex mutex_;  // inbox_, inbox_bytes_, history_, history_time_
    std::deque<std::string> inbox_;
    size_t inbox_bytes_ = 0;
    std::deque<std::string> history_;
    int64_t history_time_ = 0;

    // Used only by the worker task
    uint32_t worker_epoch_ = 0;
    std::vector<uint8_t> sound_;
    size_t sound_from_ = 0;
    size_t received_ = 0;
    size_t played_ = 0;
    std::deque<Caption> captions_;
    std::string line_, answer_, heard_;
    bool speaking_ = false;
    bool turn_done_ = false;
    bool dropping_ = false;
    bool finishing_ = false;
    int answers_ = 0;
    int64_t speaking_since_ = 0;
    int64_t app_speaking_since_ = 0;
    int64_t last_sound_ = 0;
};
