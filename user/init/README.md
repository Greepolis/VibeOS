# Init model

`init_system.c` and `userland_abi.c` model a service's states and the native
call interface. They are tested on the host and do not run on the machine.

The init that runs is [`user/prog/init.c`](../prog/init.c).
