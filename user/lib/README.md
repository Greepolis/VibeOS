# User library model

`user_api.c` models a native library's calls. It is tested on the host and no
program links it.

Native programs use the small runtime in [`user/prog`](../prog); Linux programs
bring their own C library.
