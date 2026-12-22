/* The collection's launcher (vita/launcher.c): the user's pictures drawn with vitaGL, fades
 * between them, each screen's CD track as background music and NiGHTS's own menu sounds.
 *
 * Screens: 0 NiGHTS, 1 Christmas NiGHTS (left / right switch between them), 2 About (triangle;
 * circle goes back). Cross on 0 / 1 starts that game, circle on 0 / 1 leaves the application.
 * Assets: app0:launcher/1.png, 2.png, 3.png, fade_screen.png (960 x 544); music:
 * ux0:data/NightsCollection/<id>/cd/track19.ogg (screen 0) and track15.ogg (screen 1); sound
 * effects (optional, 16-bit PCM WAV, 44.1 kHz): ux0:data/NightsCollection/nights/sfx/move.wav (a
 * change of screen) and select.wav (cross starts a game), made by tools/capture_sfx.py.
 */
#ifndef VITA_LAUNCHER_H
#define VITA_LAUNCHER_H

typedef struct {
    const char *id;      /* "nights" / "xmas": the game's folder under ux0:data/NightsCollection */
    int data_ok;         /* the game's data is there (else cross shows where to copy it) */
} LauncherGame;

/* games[0] is shown on screen 0, games[1] on screen 1; first_screen: 0 or 1.
 * vitaGL must be initialised (vglInitExtended). Draws full screen at 960 x 544, one
 * vglSwapBuffers(GL_FALSE) per frame, and turns vitaGL's vblank wait on (60 Hz).
 * Returns 0 / 1, the game to start, or -1 to leave. Before it returns, its audio thread and port,
 * its sound effects and all its GL objects are released (the game may open its own audio port at
 * once). */
int launcher_run(const LauncherGame games[2], int first_screen);

#endif
