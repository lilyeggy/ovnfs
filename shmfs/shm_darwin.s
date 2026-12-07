#include "textflag.h"

TEXT shm_open_trampoline<>(SB),NOSPLIT,$0-0
	JMP libc_shm_open(SB)
GLOBL ·shmOpenAddr(SB), RODATA, $8
DATA ·shmOpenAddr(SB)/8, $shm_open_trampoline<>(SB)

TEXT shm_unlink_trampoline<>(SB),NOSPLIT,$0-0
	JMP libc_shm_unlink(SB)
GLOBL ·shmUnlinkAddr(SB), RODATA, $8
DATA ·shmUnlinkAddr(SB)/8, $shm_unlink_trampoline<>(SB)
