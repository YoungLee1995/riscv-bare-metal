#include "qemu/osdep.h"
#include "qapi/error.h"
#include "monitor/monitor.h"

int monitor_fdset_dup_fd_add(int64_t fdset_id, int flags, Error **errp)
{
    errno = ENOSYS;
    return -1;
}

void monitor_fdset_dup_fd_remove(int dupfd)
{
}
