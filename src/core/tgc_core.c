/* license:BSD-3-Clause
 * Single translation unit build of the nugget-tgc core, for embedded targets (Game & Watch).
 * The CPU calls the machine's bus directly and reads its control registers straight from the
 * machine's I/O RAM, so the compiler can inline every memory access.
 * Build this file instead of gamecom.c + sm8500.c.
 */
#define TGC_DIRECT_BUS 1
#define TGC_BUS_DECL static inline
#define TGC_IO_RAM (M.ram)
#include "gamecom.c"
#include "sm8500.c"
