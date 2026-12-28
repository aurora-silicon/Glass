/* SPDX-License-Identifier: MIT */
/*
 * charge-limit: show or set the battery charge limit through AppleSmcGpio.
 *
 *   charge-limit                 the limit in force, the battery and the stored value
 *   charge-limit PERCENT         set it first (10..99; 100 = no limit)
 *   charge-limit watch SECONDS   one line a second
 *
 * Exit code: 0 ok, 1 the driver refused or could not be reached, 2 usage.
 * Build: aarch64-w64-mingw32-clang -O2 -static charge-limit.c -lsetupapi -ladvapi32 -o charge-limit.exe
 */
#include <windows.h>
#include <initguid.h>
#include <setupapi.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* AppleSmcGpioIoctl.h, version 3 */
DEFINE_GUID(kSmcGuid, 0x7f3ea6f2, 0x96a4, 0x4c0f, 0xb6, 0xa8, 0x2a, 0x8a, 0x55, 0xe0, 0xbe, 0x26);
#define IOCTL_SPECIFIC_FUNCTION 0x480008u
#define FN_READ_KEY 2u
#define FN_SET_CHARGE_LIMIT 7u

struct diag_in {
    uint32_t version, function;
    char key[4];
    uint32_t size, fan, rpm;
};
struct diag_out {
    uint32_t session_up, crashed;
    uint64_t shmem;
    uint32_t notifications, last_result;
    uint64_t connected;
    uint32_t size;
    uint8_t data[32];
    uint32_t key_size;
    char key_type[4];
    uint32_t key_flags;
};

static HANDLE g_smc = INVALID_HANDLE_VALUE;

static BOOL open_smc(void)
{
    HDEVINFO set = SetupDiGetClassDevsW(&kSmcGuid, NULL, NULL,
                                        DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    SP_DEVICE_INTERFACE_DATA itf = { .cbSize = sizeof(itf) };
    union {
        SP_DEVICE_INTERFACE_DETAIL_DATA_W d;
        BYTE raw[1024];
    } detail;

    if (set == INVALID_HANDLE_VALUE)
        return FALSE;
    detail.d.cbSize = sizeof(detail.d);
    if (SetupDiEnumDeviceInterfaces(set, NULL, &kSmcGuid, 0, &itf) &&
        SetupDiGetDeviceInterfaceDetailW(set, &itf, &detail.d, sizeof(detail), NULL, NULL))
        g_smc = CreateFileW(detail.d.DevicePath, GENERIC_READ | GENERIC_WRITE,
                            FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    SetupDiDestroyDeviceInfoList(set);
    return g_smc != INVALID_HANDLE_VALUE;
}

static BOOL call(uint32_t function, const char *key, uint32_t size, struct diag_out *out)
{
    struct diag_in in = { .version = 3u, .function = function, .size = size };
    DWORD got = 0;

    if (key != NULL)
        memcpy(in.key, key, 4);
    memset(out, 0, sizeof(*out));
    return DeviceIoControl(g_smc, IOCTL_SPECIFIC_FUNCTION, &in, sizeof(in), out, sizeof(*out),
                           &got, NULL) && got >= sizeof(*out);
}

/* A little-endian key of up to four bytes; -1 when the firmware has none. */
static long long read_key(const char *key, uint32_t size)
{
    struct diag_out out;
    uint32_t v = 0;

    if (!call(FN_READ_KEY, key, size, &out) || out.size != size)
        return -1;
    memcpy(&v, out.data, size);
    return v;
}

static void show_registry(void)
{
    static const wchar_t *path =
        L"SYSTEM\\CurrentControlSet\\Services\\AppleSmcGpio\\Parameters";
    DWORD v = 0, n = sizeof(v);

    if (RegGetValueW(HKEY_LOCAL_MACHINE, path, L"ChargeLimitPercent", RRF_RT_REG_DWORD, NULL, &v,
                     &n) == ERROR_SUCCESS)
        printf("stored=%lu\n", v);
    else
        printf("stored=none\n");
}

static void show(void)
{
    long long chwa = read_key("CHWA", 1), chls = read_key("CHLS", 2);
    long long charge = read_key("BUIC", 1), ma = read_key("B0AC", 2);
    unsigned limit = 100u;

    if (chwa >= 0)
        limit = chwa != 0 ? 80u : 100u;
    else if (chls >= 0 && (chls & 0xff) >= 10 && (chls & 0xff) < 100)
        limit = (unsigned)(chls & 0xff);
    printf("limit=%u drain=%d chwa=%lld chls=0x%04llx charge=%lld%% current=%dmA\n", limit,
           chls >= 0 && (chls & 0x100) != 0, chwa, chls >= 0 ? (unsigned long long)chls : 0xffffull,
           charge, ma >= 0 ? (int)(int16_t)ma : 0);
    fflush(stdout);
}

int main(int argc, char **argv)
{
    if (argc > 3 || (argc == 3 && strcmp(argv[1], "watch") != 0)) {
        fprintf(stderr, "usage: charge-limit [PERCENT | watch SECONDS]\n");
        return 2;
    }
    if (!open_smc()) {
        fprintf(stderr, "AppleSmcGpio cannot be opened (error %lu)\n", GetLastError());
        return 1;
    }
    if (argc == 2) {
        char *end;
        unsigned long percent = strtoul(argv[1], &end, 10);
        struct diag_out out;
        uint32_t applied = 0;

        if (*argv[1] == '\0' || *end != '\0' || percent < 10 || percent > 100) {
            fprintf(stderr, "PERCENT is 10..100\n");
            return 2;
        }
        if (!call(FN_SET_CHARGE_LIMIT, NULL, percent, &out)) {
            fprintf(stderr, "set failed (error %lu)\n", GetLastError());
            return 1;
        }
        memcpy(&applied, out.data, sizeof(applied));
        printf("set=%lu applied=%u\n", percent, applied);
    }
    show();
    if (argc == 3)
        for (int left = atoi(argv[2]); left > 0; left--) {
            Sleep(1000);
            show();
        }
    show_registry();
    return 0;
}
