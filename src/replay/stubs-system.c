#include "qemu/osdep.h"
#include "system/replay.h"
#include "exec/replay-core.h"

void replay_add_blocker(const char *feature)
{
}
void replay_audio_in_start(size_t *nsamples)
{
}
void replay_audio_in_sample_lr(uint64_t *left, uint64_t *right)
{
}
void replay_audio_in_finish(void)
{
}
void replay_audio_out(size_t *played)
{
}
void replay_breakpoint(void)
{
}
bool replay_can_snapshot(void)
{
    return true;
}
void replay_configure(struct QemuOpts *opts)
{
}
void replay_flush_events(void)
{
}
void replay_gdb_attached(void)
{
}
bool replay_running_debug(void)
{
    return false;
}
void replay_shutdown_request(ShutdownCause cause)
{
}
void replay_start(void)
{
}
void replay_vmstate_init(void)
{
}

#include "monitor/monitor.h"
#include "monitor/hmp.h"
#include "qapi/qapi-commands-replay.h"
#include "qapi/error.h"
#include "qemu/error-report.h"

#ifdef CONFIG_HMP
void hmp_info_replay(MonitorHMP *hmp, const QDict *qdict)
{
    error_report("replay support not available");
}

void hmp_replay_break(MonitorHMP *hmp, const QDict *qdict)
{
    error_report("replay support not available");
}

void hmp_replay_delete_break(MonitorHMP *hmp, const QDict *qdict)
{
    error_report("replay support not available");
}

void hmp_replay_seek(MonitorHMP *hmp, const QDict *qdict)
{
    error_report("replay support not available");
}
#endif

ReplayInfo *qmp_query_replay(Error **errp)
{
    error_set(errp, ERROR_CLASS_COMMAND_NOT_FOUND,
              "replay support not available");
    return NULL;
}
void qmp_replay_break(int64_t icount, Error **errp)
{
    error_set(errp, ERROR_CLASS_COMMAND_NOT_FOUND,
              "replay support not available");
}
void qmp_replay_delete_break(Error **errp)
{
    error_set(errp, ERROR_CLASS_COMMAND_NOT_FOUND,
              "replay support not available");
}
void qmp_replay_seek(int64_t icount, Error **errp)
{
    error_set(errp, ERROR_CLASS_COMMAND_NOT_FOUND,
              "replay support not available");
}


/* Recording external events is disabled; normal TCG execution always
 * delivers interrupts/exceptions and icount uses its virtual timer. */
int replay_get_instructions(void) { return 0; }
void replay_account_executed_instructions(void) {}
bool replay_exception(void) { return true; }
bool replay_interrupt(void) { return true; }
bool replay_has_exception(void) { return false; }
bool replay_has_interrupt(void) { return false; }
bool replay_has_event(void) { return false; }
void replay_async_events(void) {}
