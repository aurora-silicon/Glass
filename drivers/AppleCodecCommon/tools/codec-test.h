/* SPDX-License-Identifier: MIT */
/* codec-test.h - what the test programs of the picture engines share. For one .c file per program. */
#pragma once

#include <windows.h>

#include <io.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define GUARD 4096u             /* bytes behind every buffer that must stay as they are */

static FILE *g_Log;
static volatile LONG g_Failed, g_Passed;

static void Say(const char *Format, ...)
{
    char Line[1024];
    va_list Arguments;

    va_start(Arguments, Format);
    vsnprintf(Line, sizeof(Line), Format, Arguments);
    va_end(Arguments);
    fputs(Line, stdout);
    if (g_Log != NULL) {
        fputs(Line, g_Log);
        fflush(g_Log);
        (void)_commit(_fileno(g_Log));  /* on the disk: a hang must not lose the last line */
    }
}

static int Check(int Good, const char *Format, ...)
{
    const DWORD Error = GetLastError();
    char Line[512];
    va_list Arguments;

    if (Good) {
        InterlockedIncrement(&g_Passed);
        return 1;
    }
    va_start(Arguments, Format);
    vsnprintf(Line, sizeof(Line), Format, Arguments);
    va_end(Arguments);
    if (InterlockedIncrement(&g_Failed) <= 60) {
        Say("FAIL %s (error %lu)\n", Line, Error);
    }
    return 0;
}

/* FNV-1a, 64 bits. */
static uint64_t Hash(const uint8_t *p, size_t n)
{
    uint64_t h = 0xcbf29ce484222325ull;

    while (n--) {
        h ^= *p++;
        h *= 0x100000001b3ull;
    }
    return h;
}

static double Milliseconds(void)
{
    LARGE_INTEGER Now, Frequency;

    QueryPerformanceCounter(&Now);
    QueryPerformanceFrequency(&Frequency);
    return 1000.0 * (double)Now.QuadPart / (double)Frequency.QuadPart;
}

static uint8_t *Load(const char *Path, uint32_t *Bytes)
{
    FILE *File = fopen(Path, "rb");
    uint8_t *Data;
    long Size;

    if (File == NULL) {
        return NULL;
    }
    fseek(File, 0, SEEK_END);
    Size = ftell(File);
    rewind(File);
    Data = (uint8_t *)malloc((size_t)Size + 1u);
    if (Data != NULL && fread(Data, 1, (size_t)Size, File) != (size_t)Size) {
        free(Data);
        Data = NULL;
    }
    fclose(File);
    *Bytes = (uint32_t)Size;
    return Data;
}

#define PHASE(Name, Call)                                                                            \
    do {                                                                                             \
        LONG Before = g_Failed;                                                                      \
        double Start = Milliseconds();                                                               \
        Say("start %s\n", Name);                                                                     \
        Call;                                                                                        \
        Say("%s %s, %.0f ms\n", g_Failed == Before ? "PASS" : "FAIL", Name, Milliseconds() - Start); \
    } while (0)
