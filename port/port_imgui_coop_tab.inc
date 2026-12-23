/* Included by port_imgui_menu.cpp. Only an explicit edit changes config.json. */
static void DrawRibbonCoopTab(void) {
    const bool active = Port_Coop_IsP2Active();
    const bool parity = Port_Config_GetConsoleParity();
    bool allow = Port_Config_GetCoopP2Join();
    bool shared = Port_Config_CoopSharedHearts();

    ImGui::BeginDisabled(parity);
    if (ImGui::Checkbox("Allow player 2", &allow))
        Port_Config_SetCoopP2Join(allow);
    ImGui::EndDisabled();
    if (parity)
        ImGui::TextWrapped("Console-Parity blocks joining. Turn it off in Saves to allow co-op.");
    if (active && !Port_Config_CoopP2JoinEnabled())
        ImGui::TextWrapped("Player 2 stays in this session. Reload your file to play solo.");
    else if (active)
        ImGui::TextUnformatted("Player 2 is playing.");
    else if (Port_Config_CoopP2JoinEnabled())
        ImGui::TextWrapped("To join during play, press a player 2 movement or action button.");
    else if (!parity)
        ImGui::TextWrapped("Solo play. Saved player 2 data is kept.");

    ImGui::BeginDisabled(active);
    if (ImGui::Checkbox("Shared hearts", &shared))
        Port_Config_SetCoopSharedHearts(shared);
    ImGui::EndDisabled();
    ImGui::TextWrapped("%s %s", shared ? "Both players use one health bar." : "Each player has a health bar.",
                       active ? "Return to the title to change this." : "Choose before player 2 joins.");
    ImGui::TextWrapped("Co-op uses separate quicksave slots. Turn off co-op and reload the file to use your solo slots.");
    ImGui::Separator();
    static const char* const modes[] = { "Auto (second gamepad)", "First gamepad", "Keyboard only" };
    const int current = Port_Config_GetP2GamepadMode(false);
    int next = Port_Config_GetP2GamepadMode(true);
    ImGui::TextUnformatted("Player 2 gamepad after restart");
    ImGui::SetNextItemWidth(-1.0f);
    if (ImGui::Combo("##p2_gamepad", &next, modes, IM_ARRAYSIZE(modes)))
        Port_Config_SetP2GamepadMode(next);
    if (current != next)
        ImGui::TextWrapped("Current setting is %s. Restart the game to apply your change.", modes[current]);
    if (active || Port_Config_CoopP2JoinEnabled()) {
        const char* pad = Port_Config_P2GamepadName();
        if (pad)
            ImGui::TextWrapped("Player 2 uses %s.", pad);
        else if (current != PORT_P2_PAD_NONE)
            ImGui::TextWrapped("No player 2 gamepad connected. Keyboard controls are available.");
    }

    ImGui::Separator();
    char keys[128], buttons[128];
    const bool keyBound = Port_Config_P2BindingLabel(PORT_INPUT_START, false, keys, sizeof(keys));
    const bool padBound = current != PORT_P2_PAD_NONE &&
                          Port_Config_P2BindingLabel(PORT_INPUT_START, true, buttons, sizeof(buttons));
    if (keyBound && padBound)
        ImGui::TextWrapped("Open player 2's inventory with %s on the keyboard or %s on the gamepad.", keys, buttons);
    else if (keyBound)
        ImGui::TextWrapped("Press %s on the keyboard to open player 2's inventory.", keys);
    else if (padBound)
        ImGui::TextWrapped("Press %s on the gamepad to open player 2's inventory.", buttons);
    else
        ImGui::TextWrapped("Check player 2's Start binding to enable inventory access.");
    if (!active && Port_Config_CoopP2JoinEnabled() && current != PORT_P2_PAD_NONE &&
        Port_Reborn_IsEnabled(REBORN_FEAT_ANALOG_360_MOVEMENT))
        ImGui::TextWrapped("To join with the left stick, center it first and then tilt it at least halfway. "
                           "Adjust the deadzone in Reborn.");
    if (ImGui::CollapsingHeader("Player 2 controls") &&
        ImGui::BeginTable("##p2_controls", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("Action");
        ImGui::TableSetupColumn("Keyboard");
        ImGui::TableSetupColumn("Gamepad");
        ImGui::TableHeadersRow();
        static const struct { const char* name; PortInput input; } actions[] = {
            { "Up", PORT_INPUT_UP }, { "Down", PORT_INPUT_DOWN }, { "Left", PORT_INPUT_LEFT },
            { "Right", PORT_INPUT_RIGHT }, { "A", PORT_INPUT_A }, { "B", PORT_INPUT_B },
            { "L", PORT_INPUT_L }, { "R", PORT_INPUT_R }, { "Inventory", PORT_INPUT_START },
        };
        for (const auto& action : actions) {
            Port_Config_P2BindingLabel(action.input, false, keys, sizeof(keys));
            Port_Config_P2BindingLabel(action.input, true, buttons, sizeof(buttons));
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(action.name);
            ImGui::TableNextColumn();
            ImGui::TextWrapped("%s", keys);
            ImGui::TableNextColumn();
            ImGui::TextWrapped("%s", current == PORT_P2_PAD_NONE ? "-" : buttons);
        }
        ImGui::EndTable();
    }
}
