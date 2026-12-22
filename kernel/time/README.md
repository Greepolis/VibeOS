# Time

`timer.c` is a portable tick counter with deadlines, a **model**: `kmain`
initialises it, and the running clock is not this one.

The machine's time is elsewhere: the timer interrupt and its calibration in
`kernel/arch/x86_64/`, the wall clock in `rtc.c` there, process timers in
`kernel/sched/ptimer.c`.
