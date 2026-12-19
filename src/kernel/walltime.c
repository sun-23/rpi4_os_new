#include "walltime.h"

#include "aarch64.h"
#include "spinlock.h"

static Spinlock wt_lock = {0, "walltime", 0};
static u64 wt_epoch_sec = 0;
static u64 wt_anchor_cnt = 0;
static bool wt_synced = false;

void walltime_set_utc(u64 unix_sec)
{
    acquire(&wt_lock);
    wt_epoch_sec = unix_sec;
    wt_anchor_cnt = get_timestamp();
    wt_synced = (unix_sec > 0);
    release(&wt_lock);
}

u64 walltime_get_utc(void)
{
    acquire(&wt_lock);
    if (!wt_synced)
    {
        release(&wt_lock);
        return 0;
    }
    u64 freq = get_clock_frequency();
    u64 now = get_timestamp();
    u64 elapsed = freq ? ((now - wt_anchor_cnt) / freq) : 0;
    u64 res = wt_epoch_sec + elapsed;
    release(&wt_lock);
    return res;
}

bool walltime_is_synced(void)
{
    return wt_synced;
}
