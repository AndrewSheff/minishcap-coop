/* Each player's left stick has a 32-way walking direction. The engine
 * supplies the velocity from that direction, at normal walking speed.
 * Menus read GBA button masks instead and need a single cardinal direction. */
#include "global.h"
#include "game.h"
#include "main.h"
#include "message.h"
#include "player.h"
#include "port_analog_movement.h"
#include "port_coop.h"
#include "port_reborn.h"
#include "port_runtime_config.h"

#include <math.h>

typedef enum { WALK, MENU_P1, MENU_P2, DIALOGUE } StickMode;

typedef struct {
    u32 device;
    bool ready;
    StickMode mode;
    bool walking;
    u8 direction;
    u16 buttons;
} PlayerStick;

static PlayerStick sSticks[2];

static u16 MenuButton(float x, float y, u16 previous) {
    /* Keep a diagonal near 45 degrees from jumping between two rows
     * and columns as the stick jitters around the dividing line. */
    float ax = fabsf(x), ay = fabsf(y);
    if (previous & (DPAD_LEFT | DPAD_RIGHT))
        ax *= 1.25f;
    if (previous & (DPAD_UP | DPAD_DOWN))
        ay *= 1.25f;
    if (ax > ay)
        return x > 0 ? DPAD_RIGHT : DPAD_LEFT;
    return y > 0 ? DPAD_DOWN : DPAD_UP;
}

void Port_AnalogMovement_Poll(bool masked) {
    StickMode mode = WALK;
    if (Port_CoopItems_MenuIsP2() || Port_Coop_MenuOwnedByP2()) {
        mode = MENU_P2;
        /* The ownership flag survives until FrameTick on return to play.
         * A held cursor direction must not become a one-frame walk. */
        if (gMain.task == TASK_GAME && gMain.state == GAMETASK_MAIN && gMain.substate == GAMEMAIN_UPDATE)
            masked = true;
    } else if (gMessage.state & MESSAGE_ACTIVE)
        mode = DIALOGUE;
    else if (gMain.task != TASK_GAME || gMain.substate == GAMEMAIN_SUBTASK)
        mode = MENU_P1;
    const bool enabled = !masked && Port_Reborn_IsEnabled(REBORN_FEAT_ANALOG_360_MOVEMENT);
    const float dz = Port_Config_GetAnalogDeadzone();
    for (unsigned i = 0; i < 2; ++i) {
        PlayerStick* stick = &sSticks[i];
        float x, y;
        const u32 device = enabled ? Port_Config_GetPlayerStick(i, &x, &y) : 0;
        const u16 previous = stick->buttons;
        stick->buttons = 0;
        stick->walking = false;
        /* Never inherit a held tilt from a previous controller, an ImGui
         * overlay or an in-game menu. This does not block the other player
         * or either player's keyboard / D-pad while waiting for neutral. */
        if (!device || stick->device != device || stick->mode != mode) {
            stick->device = device;
            stick->mode = mode;
            stick->ready = false;
        }
        if (!device)
            continue;
        const float magSq = x * x + y * y;
        if (magSq <= dz * dz) {
            stick->ready = true;
            continue;
        }
        if (!stick->ready)
            continue;
        const bool joining = i == 1 && !Port_Coop_IsP2Active();
        if (joining) {
            /* A deliberate tilt from rest can join during gameplay. Don't
             * queue it through file select, a cutscene or a room load. */
            if (mode != WALK || gMain.state != GAMETASK_MAIN ||
                (gMain.substate != GAMEMAIN_UPDATE && gMain.substate != GAMEMAIN_BARRELUPDATE) ||
                gPlayerState.controlMode != CONTROL_ENABLED || gPlayerState.playerInput.playerMacro) {
                stick->ready = false;
                continue;
            }
            if (magSq < 0.5f * 0.5f)
                continue;
            stick->buttons = MenuButton(x, y, 0);
        }
        if (mode != WALK) {
            if ((mode == MENU_P1 && i != 0) || (mode == MENU_P2 && i != 1))
                continue;
            /* Hysteresis keeps a held direction from producing fresh
             * presses near the menu threshold. Respect larger deadzones. */
            const float threshold = previous ? 0.4f : 0.5f;
            if (magSq >= threshold * threshold)
                stick->buttons = MenuButton(x, y, previous);
            continue;
        }
        /* 0 is up, 8 is right. SDL positive Y points down the screen. */
        const float pi = 3.14159265358979323846f;
        const float angle = atan2f(x, -y);
        stick->direction = (u8)((int)lroundf(angle * (16.0f / pi)) & 31);
        stick->walking = true;
    }
}

u16 Port_AnalogMovement_Buttons(unsigned player) {
    return player < 2 ? sSticks[player].buttons : 0;
}

bool Port_AnalogMovement_Apply(u32* heldInputOut, u32* directionOut) {
    const PlayerStick* stick = &sSticks[Port_Coop_CurrentPlayer()];
    if (!stick->walking)
        return false;
    /* Direction bits for actions such as rolling must agree with the
     * walking angle even at small radii. Preserve attack and item bits. */
    static const u32 kDpad[8] = {
        INPUT_UP, INPUT_UP | INPUT_RIGHT, INPUT_RIGHT, INPUT_DOWN | INPUT_RIGHT,
        INPUT_DOWN, INPUT_DOWN | INPUT_LEFT, INPUT_LEFT, INPUT_UP | INPUT_LEFT,
    };
    *heldInputOut = (*heldInputOut & ~INPUT_ANY_DIRECTION) | kDpad[((stick->direction + 2) / 4) & 7];
    *directionOut = stick->direction;
    return true;
}
