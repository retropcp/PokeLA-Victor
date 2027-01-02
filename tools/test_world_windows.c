// clang -std=c11 tools/test_world_windows.c -luser32 -o build/test_world_windows.exe
#include "../runtime/platform/world_windows.h"
#include <assert.h>
#include <stdio.h>

int main(void) {
    HWND windows[4];
    RECT tile[4];
    for (int i = 0; i < 4; ++i) {
        // Invisible test windows. Reverse creation order to test enumeration.
        windows[i] = CreateWindowExW(WS_EX_TOOLWINDOW, L"STATIC", L"World layout test",
                                      WS_POPUP, 0, 0, 32, 32, NULL, NULL, NULL, NULL);
        assert(windows[i]);
        assert(SetPropW(windows[i], WORLD_WINDOW_PROP, (HANDLE)(uintptr_t)(4-i)));
        for (int k = 0; k <= i; ++k)
            assert(world_window_slot(windows[i-k], &tile[k]) == (i ? k : -1));
    }
    assert(tile[0].left == tile[2].left && tile[0].top == tile[1].top);
    assert(tile[0].right == tile[1].left && tile[0].bottom == tile[2].top);
    assert(tile[2].right == tile[3].left && tile[1].bottom == tile[3].top);
    assert(tile[3].bottom == tile[2].bottom && tile[3].right == tile[1].right);
    for (int i = 0; i < 4; ++i) DestroyWindow(windows[i]);
    puts("World window layout passed");
}
