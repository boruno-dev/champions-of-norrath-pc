/* USB DualShock 4. Read the latest available HID report without waiting for
 * the next USB poll. The display thread can also request a motor stop. */
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static HANDLE input, output;
static OVERLAPPED read_op;
static SRWLOCK motor_lock = SRWLOCK_INIT;
static int pending, motors;
static BYTE report[64], latest[64];
static DWORD retry_at;

static void motors_set(int small, int big) {
    int value = (small << 8) | big;
    if (output && motors != value) {
        BYTE data[32] = {5, 1, 0, 0, small ? 160 : 0, (BYTE)big};
        DWORD n;
        if (WriteFile(output, data, sizeof data, &n, NULL) && n == sizeof data)
            motors = value;
    }
}

static void ds4_rumble(int small, int big) {
    AcquireSRWLockExclusive(&motor_lock);
    motors_set(small, big);
    ReleaseSRWLockExclusive(&motor_lock);
}

static void ds4_close(void) {
    if (!input) return;
    AcquireSRWLockExclusive(&motor_lock);
    if (output) {
        motors_set(0, 0);
        CloseHandle(output);
        output = NULL;
    }
    ReleaseSRWLockExclusive(&motor_lock);
    if (pending) {
        DWORD n;
        CancelIoEx(input, &read_op);
        GetOverlappedResult(input, &read_op, &n, TRUE);
    }
    CloseHandle(read_op.hEvent);
    CloseHandle(input);
    input = NULL;
    pending = latest[0] = 0;
    retry_at = GetTickCount() + 1000;
}

static void ds4_find(void) {
    static int registered;
    UINT count = 0, size = sizeof(RAWINPUTDEVICELIST);
    if (GetRawInputDeviceList(NULL, &count, size) != 0 || !count) return;
    RAWINPUTDEVICELIST *list = calloc(count, size);
    if (!list) return;
    UINT total = GetRawInputDeviceList(list, &count, size);
    for (UINT i = 0; total != (UINT)-1 && i < total; ++i) {
        RID_DEVICE_INFO info = {0};
        UINT len = info.cbSize = sizeof info;
        HANDLE dev = list[i].hDevice;
        if (list[i].dwType != RIM_TYPEHID ||
            GetRawInputDeviceInfoW(dev, RIDI_DEVICEINFO, &info, &len) == (UINT)-1 ||
            info.hid.dwVendorId != 0x054c || info.hid.usUsagePage != 1 ||
            info.hid.usUsage != 5 ||
            (info.hid.dwProductId != 0x05c4 && info.hid.dwProductId != 0x09cc)) continue;
        static const WCHAR usb_prefix[] = L"\\\\?\\HID#VID_054C&PID_";
        WCHAR path[1024] = {0};
        len = 1024;
        if (GetRawInputDeviceInfoW(dev, RIDI_DEVICENAME, path, &len) == (UINT)-1 ||
            _wcsnicmp(path, usb_prefix, ARRAYSIZE(usb_prefix) - 1)) continue;
        DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE;
        HANDLE h = CreateFileW(path, GENERIC_READ, share, NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
        if (h == INVALID_HANDLE_VALUE) continue;
        ZeroMemory(&read_op, sizeof read_op);
        read_op.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
        if (!read_op.hEvent) { CloseHandle(h); continue; }
        input = h;
        h = CreateFileW(path, GENERIC_WRITE, share, NULL, OPEN_EXISTING, 0, NULL);
        AcquireSRWLockExclusive(&motor_lock);
        output = h == INVALID_HANDLE_VALUE ? NULL : h;
        motors = 0;
        ReleaseSRWLockExclusive(&motor_lock);
        if (!registered) { atexit(ds4_close); registered = 1; }
        fprintf(stderr, "[pad] USB DS4 %04lx, output %s\n", info.hid.dwProductId, output ? "available" : "unavailable");
        break;
    }
    free(list);
}

static uint16_t ds4_decode(const BYTE *r, uint8_t st[4]) {
    static const BYTE hat[16] = {1,3,2,6,4,12,8,9};
    /* PS2 order: Select, L3, R3, Start, D-pad, L2/R2, L1/R1, face. */
    unsigned b = hat[r[5] & 15] << 4;
    b |= (r[6] >> 4 & 1) | ((r[6] >> 6) << 1) | ((r[6] & 32) >> 2);
    b |= (r[6] & 3) << 10;
    if (r[8] > 64) b |= 1 << 8;
    if (r[9] > 64) b |= 1 << 9;
    for (int i = 0; i < 4; i++) {
        if (r[5] & (16 << i)) b |= 1 << (15 - i);
        BYTE v = r[i+1];
        if (v <= 104 || v >= 152) st[i ^ 2] = v;
    }
    return (uint16_t)b;
}

static uint16_t ds4_poll(uint8_t st[4]) {
    if (!input) {
        DWORD now = GetTickCount();
        if (retry_at && (LONG)(now - retry_at) < 0) return 0;
        retry_at = now + 1500;
        ds4_find();
        if (!input) return 0;
    }
    for (int i = 0; i < 64; ++i) {
        DWORD n = 0;
        if (pending) {
            if (!GetOverlappedResult(input, &read_op, &n, FALSE)) {
                if (GetLastError() == ERROR_IO_INCOMPLETE) break;
                goto lost;
            }
            pending = 0;
        } else if (!ReadFile(input, report, sizeof report, &n, &read_op)) {
            if (GetLastError() != ERROR_IO_PENDING) goto lost;
            pending = 1;
            break;
        }
        if (n != sizeof report || report[0] != 1) goto lost;
        memcpy(latest, report, n);
    }
    return latest[0] ? ds4_decode(latest, st) : 0;
lost:
    ds4_close();
    return 0;
}
