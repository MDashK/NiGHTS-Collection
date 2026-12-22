/* NiGHTS into Dreams... (Europe) */
#include "game.h"

extern const GenModule n_modules[];
extern const int n_module_count;

const GameConfig game_nights = {
    "nights", n_modules, &n_module_count, 0x06004000u,
    0x260FFC00u, 0x260FE48Cu, 0x260FFED8u, 0x260FE3FCu, 0x260FE444u, 0x060FE92Cu, 0x06001000u,
    0,
    0x0601F42Cu,
};
