#pragma once

// Unity's output goes through the functions in test_board.cpp, which also copy
// it to the log.
#ifdef __cplusplus
extern "C" {
#endif
void unityOutputStart(unsigned long baud);
void unityOutputChar(unsigned int character);
void unityOutputFlush(void);
void unityOutputComplete(void);
#ifdef __cplusplus
}
#endif

#define UNITY_OUTPUT_START() unityOutputStart(115200UL)
#define UNITY_OUTPUT_CHAR(c) unityOutputChar(c)
#define UNITY_OUTPUT_FLUSH() unityOutputFlush()
#define UNITY_OUTPUT_COMPLETE() unityOutputComplete()
