#include <windows.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef LONG (WINAPI *write_virtual_memory)(HANDLE, void *, const void *, SIZE_T, SIZE_T *);
static const LONG access_denied = (LONG)0xc0000022u;

static BOOL read_address(HANDLE pipe, uintptr_t *address, SIZE_T *page_size)
{
    char line[80] = {0};
    DWORD read;
    SIZE_T used = 0;
    ULONGLONG deadline = GetTickCount64() + 20000;
    while (used < sizeof(line) - 1 && GetTickCount64() < deadline)
    {
        DWORD available;
        if (!PeekNamedPipe(pipe, NULL, 0, NULL, &available, NULL)) return FALSE;
        if (!available)
        {
            Sleep(10);
            continue;
        }
        if (!ReadFile(pipe, line + used, 1, &read, NULL) || read != 1) return FALSE;
        if (line[used++] == '\n') return sscanf(line, "%" SCNxPTR " %zu", address, page_size) == 2;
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

    SECURITY_ATTRIBUTES attrs = {sizeof(attrs), NULL, TRUE};
    HANDLE child_output, child_stdout, child_stdin, child_input;
    if (!CreatePipe(&child_output, &child_stdout, &attrs, 0) ||
        !CreatePipe(&child_stdin, &child_input, &attrs, 0) ||
        !SetHandleInformation(child_output, HANDLE_FLAG_INHERIT, 0) ||
        !SetHandleInformation(child_input, HANDLE_FLAG_INHERIT, 0))
    {
        fputs("FAIL CreatePipe\n", log);
        return 13;
    }

    STARTUPINFOW startup = {0};
    PROCESS_INFORMATION child = {0};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = child_stdin;
    startup.hStdOutput = child_stdout;
    startup.hStdError = child_stdout;
    if (!CreateProcessW(target, NULL, NULL, NULL, TRUE, CREATE_NO_WINDOW,
                        NULL, NULL, &startup, &child))
    {
        fprintf(log, "FAIL CreateProcess error=%lu\n", GetLastError());
        return 14;
    }
    CloseHandle(child_stdin);
    CloseHandle(child_stdout);
    CloseHandle(child.hThread);

    int result = 1;
    DWORD child_result;
    DWORD signalled;
    uintptr_t address;
    SIZE_T page_size;
    if (!read_address(child_output, &address, &page_size))
    {
        fputs("FAIL target did not report its buffer\n", log);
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

    if (!WriteFile(child_input, "v", 1, &signalled, NULL) || signalled != 1 ||
        WaitForSingleObject(child.hProcess, 10000) != WAIT_OBJECT_0 ||
        !GetExitCodeProcess(child.hProcess, &child_result))
    {
        fputs("FAIL target verification timed out\n", log);
        goto done;
    }
    fprintf(log, "target verification: exit=%lu\n", child_result);
    result = !(writable && rights && protected && foreign && child_result == 0);
done:
    CloseHandle(child_input);
    CloseHandle(child_output);
    if (WaitForSingleObject(child.hProcess, 1000) == WAIT_TIMEOUT) TerminateProcess(child.hProcess, 25);
    CloseHandle(child.hProcess);
    fprintf(log, "%s\n", result ? "FAIL" : "PASS");
    fclose(log);
    return result;
}
