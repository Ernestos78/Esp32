#pragma once
#include <stdint.h>
#include <stddef.h>
#include <string>
#include "config.h"

bool ai_stt(const deskbot_cfg_t *c, const int16_t *pcm, int n, std::string &text, std::string &err);
bool ai_chat(const deskbot_cfg_t *c, const std::string &user, std::string &reply, std::string &err);
bool ai_vision(const deskbot_cfg_t *c, const uint8_t *jpg, size_t len, const std::string &question, std::string &reply, std::string &err);
void ai_stats(int *stt, int *chat, int *vision, int *backup);
