/* What the game is doing, for the log and the hang watchdog; the way
 * out of a room where it has no exit. */
#include <stdio.h>
#include "platform.h"
#include "gba.h"
#include "structs/ewram.h"
#include "constants/game_state_flags.h"
#include "constants/main.h"
#include "room_entities.h"

/* Where the game is, for log lines: "area A room R x X y Y" (or the mode). */
void Debug_Where(char *buf, size_t size)
{
    struct EwramData_EntityData *p;

    if ((uintptr_t)gEwramData < 0x02000000 || (uintptr_t)gEwramData >= 0x02040000) {
        snprintf(buf, size, "before the game");
        return;
    }
    p = gEwramData->playerState.player;
    if ((uintptr_t)p >= 0x02000000 && (uintptr_t)p < 0x02040000)
        snprintf(buf, size, "area %d room %d x %d y %d%s", gEwramData->gameState.currentArea,
                 gEwramData->gameState.currentRoom, (int)(p->posX.whole >> 16), (int)(p->posY.whole >> 16),
                 gEwramData->paused ? " paused" : "");
    else
        snprintf(buf, size, "mode %d, no player", gEwramData->gameMode);
}

/* The game's state for the hang watchdog (read from another thread while
 * the main thread is stuck: plain loads, the pointers checked first). */
void Debug_HangState(char *buf, size_t size)
{
    char where[96];

    if ((uintptr_t)gEwramData < 0x02000000 || (uintptr_t)gEwramData >= 0x02040000) {
        snprintf(buf, size, "before the game");
        return;
    }
    Debug_Where(where, sizeof(where));
    snprintf(buf, size, "%s; game frame %lu, mode %d, subMode %d step %d, paused %d, event %d", where,
             (unsigned long)gEwramData->frameCounter, gEwramData->gameMode, gEwramData->gameState.subMode,
             gEwramData->gameState.subModeStep, gEwramData->paused,
             (gEwramData->gameState.stateFlags & STATE_EVENT_RUNNING) != 0);
}

/* Log game mode changes. */
void Debug_WatchState(unsigned long frame)
{
    static int sLastMode = -1, sLastSubMode = -1;
    int mode;

    if ((uintptr_t)gEwramData < 0x02000000 || (uintptr_t)gEwramData >= 0x02040000)
        return;
    mode = gEwramData->gameMode;
    if (mode != sLastMode) {
        Platform_Log("game mode %d -> %d", sLastMode, mode);
        sLastMode = mode;
    }
    if (mode == GAME_MODE_IN_GAME && gEwramData->gameState.subMode != sLastSubMode) {
        if (gEwramData->gameState.subMode == 7 || sLastSubMode == 7)
            Platform_Log("in-game sub-mode %d -> %d (7: the warp room's map)", sLastSubMode,
                         gEwramData->gameState.subMode);
        sLastSubMode = gEwramData->gameState.subMode;
    }
    if (frame % 600 == 0) {
        struct EwramData_EntityData *p = gEwramData->playerState.player;
        if ((uintptr_t)p >= 0x02000000 && (uintptr_t)p < 0x02040000)
            Platform_Log("game frame %lu, area %d room %d, player x %d y %d, mode %d, "
                         "subMode %d step %d, paused %d, event %d",
                         (unsigned long)gEwramData->frameCounter,
                         gEwramData->gameState.currentArea, gEwramData->gameState.currentRoom,
                         p->posX.whole >> 16, p->posY.whole >> 16, mode,
                         gEwramData->gameState.subMode, gEwramData->gameState.subModeStep,
                         gEwramData->paused,
                         (gEwramData->gameState.stateFlags & STATE_EVENT_RUNNING) != 0);
        else
            Platform_Log("game frame %lu, no player, mode %d/%d/%d",
                         (unsigned long)gEwramData->frameCounter, mode,
                         gEwramData->gameModeUpdateStage, gEwramData->gameModeSubStage);
    }
}

/* Does Room_Load come to a room from here? It follows nextDefinition to the
 * first definition marked 0xFFFF. */
static int RoomLoads(const struct RoomDefinition *room)
{
    int i;

    for (i = 0; i < 1000; i++) {
        uint32_t a = (uint32_t)(uintptr_t)room;
        if (a < 0x08000000 || a > 0x08800000 - sizeof(*room) || a & 3)
            return 0;
        if (room->definitionChainMarker == 0xFFFF)
            return 1;
        room = room->nextDefinition;
    }
    return 0;
}

/* The exit the game found for a player leaving the room (replacements.txt).
 * Where the room has none, the search went on in the data behind its exits:
 * what it finds there is an exit of another room (glitch warps), or no exit
 * at all, on which the GBA freezes with a black screen. In that case the
 * same room is loaded again, at the place the player entered it. Returns 1
 * if it was. */
s32 Port_NoExit(struct GameState *gameState, struct RoomTransitionPart *part)
{
    struct EwramData_EntityData *player = gEwramData->playerState.player;
    struct RoomDefinition *room = gameState->currentRoomDefinition;
    int loads = RoomLoads(part->destination);

    if (part < room->roomParts + room->roomPartCount)
        return 0;
    Platform_Log("no exit at x %d y %d of area %d room %d: %s (entry at %08lx, room %08lx)",
                 player->posX.part16.integer, player->posY.part16.integer,
                 gameState->currentArea, gameState->currentRoom,
                 loads ? "glitch warp" : "the GBA freezes, back to its entry",
                 (unsigned long)(uintptr_t)part, (unsigned long)(uintptr_t)part->destination);
    if (loads)
        return 0;
    player->posX.part16.integer = gameState->savedPlayerX;
    player->posY.part16.integer = gameState->savedPlayerY;
    player->velX.whole = 0;
    player->velY.whole = 0;
    gEwramData->bgInfo[1].xVel.whole = 0;
    gEwramData->bgInfo[1].yVel.whole = 0;
    Room_Load(room, gameState->savedCameraX, gameState->savedCameraY);
    return 1;
}
