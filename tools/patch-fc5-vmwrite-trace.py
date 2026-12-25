#!/usr/bin/env python3
"""Trace Wine's existing Far Cry 5 launcher writes without logging data or addresses."""
from pathlib import Path
import sys


ANCHOR = """/* write data to a process address space */
DECL_HANDLER(write_process_memory)
{
    struct process *process;

    if ((process = get_process_from_handle( req->handle, PROCESS_VM_WRITE )))
    {
        data_size_t len = get_req_data_size();
        reply->written = 0;
        if (len) write_process_memory( process, req->addr, len, get_req_data(), &reply->written );
        release_object( process );
    }
}
"""

TRACED = r"""#ifdef WINE_IOS
static int vmwrite_trace_image_is( const struct process *process, const char *name )
{
    size_t start, end, i;

    if (!process || !process->image) return 0;
    end = process->imagelen / sizeof(*process->image);
    while (end && !process->image[end - 1]) end--;
    for (start = end; start && process->image[start - 1] != '\\' &&
         process->image[start - 1] != '/'; start--) {}
    if (end - start != strlen( name )) return 0;

    for (i = 0; i < end - start; i++)
    {
        WCHAR c = process->image[start + i];
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
        if (c != (unsigned char)name[i]) return 0;
    }
    return 1;
}

static void vmwrite_trace( const struct process *target, data_size_t written, int attempted, int guest_view )
{
    const char *flag = getenv( "MADEIRA_FC5_VMWRITE_TRACE" );
    const struct process *source = current->process;
    const char *writer, *stage;
    unsigned int status;

    if (!flag || strcmp( flag, "1" )) return;
    if (vmwrite_trace_image_is( source, "ubisoftgamelauncher64.exe" )) writer = "UbisoftGameLauncher64.exe";
    else if (vmwrite_trace_image_is( source, "ubisoftgamelauncher.exe" )) writer = "UbisoftGameLauncher.exe";
    else return;
    if (target && !vmwrite_trace_image_is( target, "farcry5.exe" )) return;

    status = get_error();
    /* mach_ios.c resolves the target task port from trace_data and returns
     * STATUS_ACCESS_DENIED before attempting a Mach write when it is absent. */
    stage = !target ? "handle" : guest_view ? "guest-view" : attempted && !target->trace_data &&
            status == STATUS_ACCESS_DENIED ? "task-port" : "server";
    fprintf( stderr, "[NtWriteVirtualMemory/%s] writer=%s:%04x target=%s:%04x status=0x%08x written=%u\n",
             stage, writer, (unsigned int)source->id, target ? "FarCry5.exe" : "unknown",
             target ? (unsigned int)target->id : 0, status, (unsigned int)written );
}
#endif

/* write data to a process address space */
DECL_HANDLER(write_process_memory)
{
    struct process *process;

    if ((process = get_process_from_handle( req->handle, PROCESS_VM_WRITE )))
    {
        data_size_t len = get_req_data_size();
        reply->written = 0;
#ifdef WINE_IOS
        const char *enabled = getenv( "MADEIRA_GUEST_VM_WRITE" );
        int guest_view = len && enabled && !strcmp( enabled, "1" ) && process != current->process &&
                         !process->trace_data && process->unix_pid == getpid() && current->process->unix_pid == getpid();
        if (guest_view)
        {
            extern unsigned int ios_write_guest_process_memory( unsigned int, const void *, char *, const void *, data_size_t );
            unsigned int status = STATUS_ACCESS_DENIED;

            if (process->running_threads && is_process_init_done( process ) && process->peb &&
                (uintptr_t)req->addr == req->addr)
                status = ios_write_guest_process_memory( process->id, (const void *)(uintptr_t)process->peb,
                                                         (char *)(uintptr_t)req->addr, get_req_data(), len );
            set_error( status );
            if (!status) reply->written = len;
        }
        else
#endif
        if (len) write_process_memory( process, req->addr, len, get_req_data(), &reply->written );
#ifdef WINE_IOS
        vmwrite_trace( process, reply->written, !!len, guest_view );
#endif
        release_object( process );
    }
#ifdef WINE_IOS
    else vmwrite_trace( NULL, 0, 0, 0 );
#endif
}
"""


def main():
    source = Path(sys.argv[1])
    text = source.read_text()
    if TRACED in text:
        return
    if text.count(ANCHOR) != 1:
        raise SystemExit("The pinned Wine write_process_memory handler changed")
    source.write_text(text.replace(ANCHOR, TRACED))


if __name__ == "__main__":
    main()
