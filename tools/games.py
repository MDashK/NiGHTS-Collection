"""The two games: where their program and code overlays run.

Overlay load addresses were found with find_overlays.py and checked against the calls to the game's
file loader (NiGHTS 0x06006C12, Christmas NiGHTS 0x06006C6A: r4 = file name, r5 = destination).
"""

MAIN_BASE = 0x06004000

GAMES = {
    'nights': {
        'prefix': 'n',
        'loader': 0x06006C12,
        'overlays': (
            [('PRG%dP' % i, 0x060B0000) for i in range(1, 7)] + [('PRG7P', 0x060C0000)] +
            [('PRG%dM' % i, 0x060C0000) for i in range(1, 8)] +
            [('SEL', 0x060C0000), ('END', 0x060C0000), ('PRGMOVIE', 0x060B9800)]
        ),
    },
    # the USA disc (t24): the same program, moved a few bytes in places; the same overlays and loader
    'nightsu': {
        'prefix': 'u',
        'loader': 0x06006C12,
        'overlays': (
            [('PRG%dP' % i, 0x060B0000) for i in range(1, 7)] + [('PRG7P', 0x060C0000)] +
            [('PRG%dM' % i, 0x060C0000) for i in range(1, 8)] +
            [('SEL', 0x060C0000), ('END', 0x060C0000), ('PRGMOVIE', 0x060B9800)]
        ),
    },
    'xmas': {
        'prefix': 'x',
        'loader': 0x06006C6A,
        'overlays': [
            ('PRG1P', 0x060B0000), ('PRG1PM', 0x060B0000), ('PRG1PX', 0x060B0000),
            ('PRG1PXM', 0x060B0000), ('PRG2P', 0x060B0000), ('PRGMBOX', 0x060B0000),
            ('PRG1M', 0x060C0000), ('PRG1MX', 0x060C0000), ('PRG2M', 0x060C0000),
            ('SEL', 0x060C0000), ('END', 0x060C0000), ('ALVIEW', 0x060C0000),
            ('MEKURI', 0x060C0000),
            ('PRGMOVIE', 0x060B9800), ('PRGMOVX', 0x060B9800),
            # t31: the museum's programs (test 26: interpreted, the picture changes slow, the music
            # stopping): the loader's table at 0x0605560C (USA; 0x0605571C Europe) gives PRGMUSE and
            # PRGGOODS 0x060B8000, PRGOMOV 0x060B0000
            ('PRGMUSE', 0x060B8000), ('PRGGOODS', 0x060B8000), ('PRGOMOV', 0x060B0000),
        ],
    },
    # Christmas NiGHTS from the USA disc (t25): as nightsu
    'xmasu': {
        'prefix': 'y',
        'loader': 0x06006C66,
        'overlays': [
            ('PRG1P', 0x060B0000), ('PRG1PM', 0x060B0000), ('PRG1PX', 0x060B0000),
            ('PRG1PXM', 0x060B0000), ('PRG2P', 0x060B0000), ('PRGMBOX', 0x060B0000),
            ('PRG1M', 0x060C0000), ('PRG1MX', 0x060C0000), ('PRG2M', 0x060C0000),
            ('SEL', 0x060C0000), ('END', 0x060C0000), ('ALVIEW', 0x060C0000),
            ('MEKURI', 0x060C0000),
            ('PRGMOVIE', 0x060B9800), ('PRGMOVX', 0x060B9800),
            # t31: the museum's programs (test 26: interpreted, the picture changes slow, the music
            # stopping): the loader's table at 0x0605560C (USA; 0x0605571C Europe) gives PRGMUSE and
            # PRGGOODS 0x060B8000, PRGOMOV 0x060B0000
            ('PRGMUSE', 0x060B8000), ('PRGGOODS', 0x060B8000), ('PRGOMOV', 0x060B0000),
        ],
    },
}
