#pragma once

#include <string>

// Voice tool that searches the internet from the board.
void RegisterWebTools();

// The user's own Gemini settings, written to the board by install.py. Empty key: not installed.
std::string GeminiKey();
std::string GeminiVoice();
