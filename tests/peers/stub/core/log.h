#pragma once
extern int g_logLines;
#define XLS_LOG_INFO(...) (++g_logLines)
