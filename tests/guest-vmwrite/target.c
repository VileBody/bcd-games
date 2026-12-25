#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

int main(void)
{
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    SIZE_T page_size = info.dwPageSize;
    volatile unsigned char *buffer = VirtualAlloc(NULL, 2 * page_size,
                                                  MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    volatile unsigned char *executable = VirtualAlloc(NULL, page_size,
                                                      MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!buffer || !executable) return 20;
    memset((void *)executable, 0x22, page_size);
    memset((void *)buffer, 0x11, 2 * page_size);

    DWORD previous;
    if (!VirtualProtect((void *)(buffer + page_size), page_size, PAGE_READONLY, &previous))
        return 21;

    /* The child owns the data buffer and sets its protection before publishing it. */
    if (!VirtualProtect((void *)executable, page_size, PAGE_EXECUTE_READWRITE, &previous))
        return 28;
    MEMORY_BASIC_INFORMATION mapping;
    if (!VirtualQuery((const void *)executable, &mapping, sizeof(mapping)) ||
        mapping.Protect != PAGE_EXECUTE_READWRITE) return 26;

    /* All files used by the pair are in the test directory. */
    const uintptr_t ready_values[] = {(uintptr_t)buffer, (uintptr_t)page_size, (uintptr_t)executable};
    FILE *ready = fopen("BcdVmWriteReady.bin", "wb");
    if (!ready) return 22;
    BOOL ready_written = fwrite(ready_values, sizeof(ready_values), 1, ready) == 1;
    if (fclose(ready) != 0 || !ready_written) return 22;

    ULONGLONG deadline = GetTickCount64() + 30000;
    while (GetFileAttributesW(L"BcdVmWriteVerify.flag") == INVALID_FILE_ATTRIBUTES)
    {
        if (GetTickCount64() >= deadline) return 25;
        Sleep(10);
    }

    for (SIZE_T index = 0; index < 8; ++index)
        if (buffer[index] != (unsigned char)(0x4b + index)) return 23;
    for (SIZE_T index = 8; index < 2 * page_size; ++index)
        if (buffer[index] != 0x11) return 24;
    if (!VirtualQuery((const void *)executable, &mapping, sizeof(mapping)) ||
        mapping.Protect != PAGE_EXECUTE_READWRITE) return 26;
    for (SIZE_T index = 0; index < page_size; ++index)
        if (executable[index] != 0x22) return 27;
    return 0;
}
