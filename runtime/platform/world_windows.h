// Opt-in layout for play-world.cmd. Only act on our own SDL window.
#pragma once
#include <windows.h>
#include <stdint.h>

#define WORLD_WINDOW_PROP L"PokeLA-Victor.WorldTest.Start"
typedef struct {
    HWND first, self;
    uintptr_t started, earliest;
    unsigned count, slot;
} WorldWindows;

static BOOL CALLBACK world_find_window(HWND w, LPARAM data) {
    WorldWindows *list = (WorldWindows *)data;
    uintptr_t stamp = (uintptr_t)GetPropW(w, WORLD_WINDOW_PROP);
    if (!stamp) return TRUE;
    list->count++;
    if (stamp < list->started || (stamp == list->started && (uintptr_t)w < (uintptr_t)list->self))
        list->slot++;
    if (!list->first || stamp < list->earliest ||
        (stamp == list->earliest && (uintptr_t)w < (uintptr_t)list->first)) {
        list->first = w;
        list->earliest = stamp;
    }
    return TRUE;
}

static int world_window_slot(HWND w, RECT *tile) {
    if (!w) return -1;
    uintptr_t stamp = (uintptr_t)GetPropW(w, WORLD_WINDOW_PROP);
    if (!stamp) {
        FILETIME created, exited, kernel, user;
        if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) return -1;
        stamp = (uintptr_t)(((uint64_t)created.dwHighDateTime << 32) | created.dwLowDateTime);
        if (!SetPropW(w, WORLD_WINDOW_PROP, (HANDLE)stamp)) return -1;
    }
    WorldWindows list = {0};
    list.self = w;
    list.started = stamp;
    if (!EnumWindows(world_find_window, (LPARAM)&list) || list.count < 2 || list.slot >= 4) return -1;
    MONITORINFO m = {0};
    m.cbSize = sizeof m;
    if (!GetMonitorInfoW(MonitorFromWindow(list.first, MONITOR_DEFAULTTOPRIMARY), &m)) return -1;
    RECT r = m.rcWork;
    LONG x = r.left+(r.right-r.left)/2, y = r.top+(r.bottom-r.top)/2;
    if (list.slot & 1) r.left = x; else r.right = x;
    if (list.slot & 2) r.top = y; else r.bottom = y;
    *tile = r;
    return (int)list.slot;
}
