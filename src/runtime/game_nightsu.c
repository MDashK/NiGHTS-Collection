/* NiGHTS into Dreams... (USA): the European program moved a few bytes in places (work/ntsc/mapaddr.py:
 * tools/entries_nightsu.txt), the same slave job loop and variables; 60 Hz */
#include "game.h"

extern const GenModule u_modules[];
extern const int u_module_count;

const GameConfig game_nightsu = {
    "nightsu", u_modules, &u_module_count, 0x06004000u,
    0x260FFC00u, 0x260FE48Cu, 0x260FFED8u, 0x260FE3FCu, 0x260FE444u, 0x060FE92Cu, 0x06001000u,
    1,
    0x0601F434u,
};
