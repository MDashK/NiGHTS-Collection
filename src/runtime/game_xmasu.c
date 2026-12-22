/* Christmas NiGHTS into Dreams... (USA): the European program 4 bytes lower from 0x06004135 on, and
 * moved a few bytes in places (work/ntsc/mapaddr.py --xmas: tools/entries_xmasu.txt), the same slave
 * job loop (0x06005FC0 here) and variables; 60 Hz */
#include "game.h"

extern const GenModule y_modules[];
extern const int y_module_count;

const GameConfig game_xmasu = {
    "xmasu", y_modules, &y_module_count, 0x06004000u,
    0x260FFB00u, 0x260FE4ACu, 0x260FFDD8u, 0x260FE41Cu, 0x260FE464u, 0x060FE94Cu, 0x06001000u,
    1,
    0x06023598u,
};
