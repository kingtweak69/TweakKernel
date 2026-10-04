#pragma once

#include "tweak/frame.h"

void process_enter(void) TWEAK_NORETURN;
int process_user_exception(InterruptFrame *frame);
InterruptFrame *process_resume_frame(InterruptFrame *frame);
