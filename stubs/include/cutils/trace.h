// Host build: shadows libcutils' trace.h, whose <stdatomic.h> include breaks under g++.
#pragma once
#define ATRACE_TAG_ADB 0
