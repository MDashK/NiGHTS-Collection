/* Christmas NiGHTS into Dreams... (Europe): the same slave job loop (0x06005FC4), other variables */
#include "game.h"

extern const GenModule x_modules[];
extern const int x_module_count;

const GameConfig game_xmas = {
    "xmas", x_modules, &x_module_count, 0x06004000u,
    0x260FFB00u, 0x260FE4ACu, 0x260FFDD8u, 0x260FE41Cu, 0x260FE464u, 0x060FE94Cu, 0x06001000u,
    0,
    0x060235E0u,
};
