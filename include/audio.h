#pragma once
#include <task/pcb.h>
#include <xaudio.h>
void audio_init();
void audio_process_exit(pcb_t owner);
XAudioResult audio_syscall(uint64_t operation, uint64_t a, uint64_t b, uint64_t c, uint64_t d);
