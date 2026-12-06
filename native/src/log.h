#pragma once
#ifdef __ANDROID__
#include <android/log.h>
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "SplatQuest", __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "SplatQuest", __VA_ARGS__)
#else
#include <cstdio>
#define LOGI(...) (fprintf(stderr, "[SplatQuest] " __VA_ARGS__), fputc('\n', stderr))
#define LOGE(...) (fprintf(stderr, "[SplatQuest] ERROR: " __VA_ARGS__), fputc('\n', stderr))
#endif
