#include <windows.h>
#include <stdint.h>
#include <stdio.h>

typedef LONG (WINAPI *write_virtual_memory)(HANDLE, void *, const void *, SIZE_T, SIZE_T *);
static const LONG access_denied = (LONG)0xc0000022u;

static BOOL read_address(HANDLE target, uintptr_t *address, SIZE_T *page_size, uintptr_t *executable)
{
    ULONGLONG deadline = GetTickCount64() + 20000;
    while (GetTickCount64() < deadline)
    {
        FILE *ready = fopen("BcdVmWriteReady.bin", "rb");
        if (ready)
        {
            uintptr_t values[3];
            BOOL read = fread(values, sizeof(values), 1, ready) == 1;
            fclose(ready);
            if (read)
            {
                *address = values[0];
                *page_size = values[1];
                *executable = values[2];
                return TRUE;
            }
        }
        if (WaitForSingleObject(target, 10) != WAIT_TIMEOUT) return FALSE;
    }
    return FALSE;
}

int main(void)
{
    FILE *log = fopen("BcdVmWriteResult.txt", "w");
    if (!log) return 10;
    setvbuf(log, NULL, _IONBF, 0);

    WCHAR target[MAX_PATH];
    DWORD length = GetModuleFileNameW(NULL, target, MAX_PATH);
    WCHAR *file_name = wcsrchr(target, L'\\');
    if (!length || length >= MAX_PATH || !file_name ||
        file_name - target + ARRAYSIZE(L"BcdVmWriteTarget.exe") >= MAX_PATH)
    {
        fputs("FAIL target path\n", log);
        return 11;
    }
    wcscpy(file_name + 1, L"BcdVmWriteTarget.exe");
    write_virtual_memory write_memory = (write_virtual_memory)(void *)GetProcAddress(
        GetModuleHandleW(L"ntdll.dll"), "NtWriteVirtualMemory");
    if (!write_memory)
    {
        fputs("FAIL NtWriteVirtualMemory export\n", log);
        return 12;
    }

    DeleteFileW(L"BcdVmWriteReady.bin");
    DeleteFileW(L"BcdVmWriteVerify.flag");
    STARTUPINFOW startup = {0};
    PROCESS_INFORMATION child = {0};
    startup.cb = sizeof(startup);
    if (!CreateProcessW(target, NULL, NULL, NULL, FALSE, CREATE_NO_WINDOW,
                        NULL, NULL, &startup, &child))
    {
        fprintf(log, "FAIL CreateProcess error=%lu\n", GetLastError());
        return 14;
    }
    CloseHandle(child.hThread);

    int result = 1;
    DWORD child_result;
    uintptr_t address;
    SIZE_T page_size;
    uintptr_t executable;
    if (!read_address(child.hProcess, &address, &page_size, &executable))
    {
        if (GetExitCodeProcess(child.hProcess, &child_result))
            fprintf(log, "FAIL target did not report its buffer, exit=%lu\n", child_result);
        else fputs("FAIL target did not report its buffer\n", log);
        goto done;
    }

    const unsigned char sample[] = {0x4b, 0x4c, 0x4d, 0x4e, 0x4f, 0x50, 0x51, 0x52};
    SIZE_T bytes = 0;
    LONG status = write_memory(child.hProcess, (void *)address, sample, sizeof(sample), &bytes);
    fprintf(log, "writable: status=0x%08lx bytes=%zu\n", (unsigned long)(ULONG)status, bytes);
    BOOL writable = !status && bytes == sizeof(sample);

    HANDLE limited = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, child.dwProcessId);
    BOOL rights = FALSE;
    if (limited)
    {
        bytes = 0;
        status = write_memory(limited, (void *)address, sample, sizeof(sample), &bytes);
        fprintf(log, "read-only handle: status=0x%08lx bytes=%zu\n",
                (unsigned long)(ULONG)status, bytes);
        rights = status == access_denied && bytes == 0;
        CloseHandle(limited);
    }
    else fputs("FAIL restricted process handle\n", log);

    bytes = 0;
    status = write_memory(child.hProcess, (void *)(address + page_size), sample, sizeof(sample), &bytes);
    fprintf(log, "read-only page: status=0x%08lx bytes=%zu\n", (unsigned long)(ULONG)status, bytes);
    BOOL protected = status < 0 && bytes == 0;

    /* An address owned only by this Writer is not an address in the Target. */
    volatile unsigned char *local = VirtualAlloc(NULL, page_size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    BOOL foreign = FALSE;
    if (local)
    {
        *local = 0x77;
        bytes = 0;
        status = write_memory(child.hProcess, (void *)local, sample, sizeof(sample), &bytes);
        fprintf(log, "writer-owned address: status=0x%08lx bytes=%zu\n",
                (unsigned long)(ULONG)status, bytes);
        foreign = status < 0 && bytes == 0 && *local == 0x77;
        VirtualFree((void *)local, 0, MEM_RELEASE);
    }
    else fputs("FAIL writer buffer allocation\n", log);

    DWORD previous_protection;
    BOOL exec_check = FALSE;
    if (VirtualProtectEx(child.hProcess, (void *)executable, page_size,
                         PAGE_EXECUTE_READWRITE, &previous_protection))
    {
        fputs("PAGE_EXECUTE_READWRITE protect: ok\n", log);
        bytes = 0;
        status = write_memory(child.hProcess, (void *)executable, sample, sizeof(sample), &bytes);
        fprintf(log, "PAGE_EXECUTE_READWRITE write: status=0x%08lx bytes=%zu\n",
                (unsigned long)(ULONG)status, bytes);
        exec_check = status == (LONG)0x8000000du && bytes == 0;
    }
    else fprintf(log, "PAGE_EXECUTE_READWRITE protect: error=%lu\n", GetLastError());

    HANDLE verify = CreateFileW(L"BcdVmWriteVerify.flag", GENERIC_WRITE, FILE_SHARE_READ,
                                NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (verify != INVALID_HANDLE_VALUE) CloseHandle(verify);
    if (verify == INVALID_HANDLE_VALUE || WaitForSingleObject(child.hProcess, 10000) != WAIT_OBJECT_0 ||
        !GetExitCodeProcess(child.hProcess, &child_result))
    {
        fputs("FAIL target verification timed out\n", log);
        goto done;
    }
    fprintf(log, "target verification: exit=%lu\n", child_result);
    result = !(writable && rights && protected && foreign && exec_check && child_result == 0);
done:
    if (WaitForSingleObject(child.hProcess, 1000) == WAIT_TIMEOUT) TerminateProcess(child.hProcess, 25);
    CloseHandle(child.hProcess);
    DeleteFileW(L"BcdVmWriteReady.bin");
    DeleteFileW(L"BcdVmWriteVerify.flag");
    fprintf(log, "%s\n", result ? "FAIL" : "PASS");
    fclose(log);
    return result;
}
