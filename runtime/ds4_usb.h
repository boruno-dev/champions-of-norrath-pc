/* USB and Bluetooth DualShock 4. Read the latest available HID report without waiting for
 * the next USB poll. The display thread can also request a motor stop. */
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    HANDLE input, output, device;
    OVERLAPPED read_op;
    int pending, motors;
    int bluetooth;
    BYTE report[547], latest[10]; /* Windows pads BT reads to the largest HID report. */
} Ds4;
static Ds4 ds4[4];
static SRWLOCK motor_lock = SRWLOCK_INIT;

static void motors_set(Ds4 *pad, int small, int big) {
    int value = (small << 8) | big;
    if (pad->output && pad->motors != value) {
        BYTE data[32] = {5, 1, 0, 0, small ? 160 : 0, (BYTE)big};
        DWORD n;
        if (WriteFile(pad->output, data, sizeof data, &n, NULL) && n == sizeof data)
            pad->motors = value;
    }
}

static void ds4_close(Ds4 *pad) {
    if (!pad->input) return;
    AcquireSRWLockExclusive(&motor_lock);
    if (pad->output) {
        motors_set(pad, 0, 0);
        CloseHandle(pad->output);
        pad->output = NULL;
    }
    ReleaseSRWLockExclusive(&motor_lock);
    if (pad->pending) {
        DWORD n;
        CancelIoEx(pad->input, &pad->read_op);
        GetOverlappedResult(pad->input, &pad->read_op, &n, TRUE);
    }
    CloseHandle(pad->read_op.hEvent);
    CloseHandle(pad->input);
    pad->input = NULL;
    pad->pending = pad->latest[0] = 0;
    pad->device = NULL;
}

static void ds4_find(void) {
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
        static const WCHAR bt_prefix[] = L"\\\\?\\HID#{00001124-0000-1000-8000-00805F9B34FB}";
        static const WCHAR usb_prefix[] = L"\\\\?\\HID#VID_054C&PID_";
        WCHAR path[1024] = {0};
        len = 1024;
        if (GetRawInputDeviceInfoW(dev, RIDI_DEVICENAME, path, &len) == (UINT)-1) continue;
        int bt = !_wcsnicmp(path, bt_prefix, ARRAYSIZE(bt_prefix) - 1);
        if (!bt && _wcsnicmp(path, usb_prefix, ARRAYSIZE(usb_prefix) - 1)) continue;
        int j = 0;
        while (j < 4 && ds4[j].device != dev) ++j;
        if (j < 4) continue;
        j = 0;
        while (j < 4 && ds4[j].input) ++j;
        if (j == 4) break;
        Ds4 *pad = &ds4[j];
        DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE;
        HANDLE h = CreateFileW(path, GENERIC_READ, share, NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
        if (h == INVALID_HANDLE_VALUE) continue;
        ZeroMemory(&pad->read_op, sizeof pad->read_op);
        pad->read_op.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
        if (!pad->read_op.hEvent) { CloseHandle(h); continue; }
        pad->device = dev;
        pad->input = h;
        pad->bluetooth = bt;
        h = bt ? INVALID_HANDLE_VALUE : CreateFileW(path, GENERIC_WRITE, share, NULL, OPEN_EXISTING, 0, NULL);
        AcquireSRWLockExclusive(&motor_lock);
        pad->output = h == INVALID_HANDLE_VALUE ? NULL : h;
        pad->motors = 0;
        ReleaseSRWLockExclusive(&motor_lock);
        fprintf(stderr, "[pad] %s DS4 %04lx, output %s\n", bt ? "Bluetooth" : "USB", info.hid.dwProductId, pad->output ? "available" : "unavailable");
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

/* Basic Bluetooth reports match the USB layout. Extended ones have two
 * transport bytes between the report ID and the first stick. */
static int ds4_unpack(Ds4 *pad, DWORD n) {
    const BYTE *r = pad->report;
    if (n < 10) return 0;
    if (pad->bluetooth && n >= 78 && r[0] == 0x11) r += 2;
    else if (r[0] != 1 || (!pad->bluetooth && n != 64)) return 0;
    memcpy(pad->latest, r, 10);
    pad->latest[0] = 1;
    return 1;
}

static uint16_t ds4_poll(Ds4 *pad, uint8_t st[4]) {
    if (!pad->input) return 0;
    for (int i = 0; i < 64; ++i) {
        DWORD n = 0;
        if (pad->pending) {
            if (!GetOverlappedResult(pad->input, &pad->read_op, &n, FALSE)) {
                if (GetLastError() == ERROR_IO_INCOMPLETE) break;
                goto lost;
            }
            pad->pending = 0;
        } else if (!ReadFile(pad->input, pad->report, pad->bluetooth ? sizeof pad->report : 64, &n, &pad->read_op)) {
            if (GetLastError() != ERROR_IO_PENDING) goto lost;
            pad->pending = 1;
            break;
        }
        if (!ds4_unpack(pad, n)) continue;
    }
    return pad->latest[0] ? ds4_decode(pad->latest, st) : 0;
lost:
    ds4_close(pad);
    return 0;
}
