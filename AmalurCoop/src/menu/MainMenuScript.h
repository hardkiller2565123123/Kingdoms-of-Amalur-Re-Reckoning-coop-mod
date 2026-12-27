#pragma once

// Executed by the game's own HavokScript VM after the original main_menu
// module finishes loading. Native button_tree owns layout, focus and input.
inline constexpr char kMultiplayerMenuScript[] = R"AmalurLua(
local install_labels = function() end
local installed, install_error = pcall(function()
local menu = _G.main_menu
assert(menu, "main_menu module unavailable")
if menu and not menu.amalur_coop_installed then
    local original_info = menu.get_button_tree_info
    local original_update = menu.on_update_event
    local multiplayer_id = 0x414301
    local host_id = 0x414302
    local join_id = 0x414303
    local status_id = 0x414304
    local address_id = 0x414305
    local status = "Choose Host or Join, then your character."
    local ticks = 0
    local save_pending = false
    local LOAD_GAME, NEW_GAME = 735424, 3317063
    local function open_native(id)
        -- Select the game's own Load Game or New Game node through native
        -- navigation. This preserves save-device checks, lazy window loading,
        -- the difficulty choice and Back behavior.
        local tree = menu.m_button_tree
        local node = tree and tree:find_node(id)
        assert(node and not node.disabled, "That menu is unavailable")
        -- launch_into hides windows but skips normal close/exit callbacks.
        -- Unwind through native Back navigation so module focus is released.
        local depth = 0
        while not tree:is_root() and depth < 8 do
            tree:go_up_a_level()
            depth = depth + 1
        end
        assert(tree:is_root(), "Could not return to the main menu")
        tree:set_highlight(tree.m_lookup_table[id].index)
        tree:go_down_a_level()
    end
    local function refresh_status(text)
        status = text or status
        if menu.m_button_tree then
            menu.m_button_tree:change_button_title(status_id, status)
        end
    end
    local function host(target)
        if save_pending then return end
        refresh_status(print("__AmalurCoop:host"))
        save_pending = target or LOAD_GAME
    end
    local function join(target)
        if save_pending then return end
        refresh_status(print("__AmalurCoop:join"))
        save_pending = target or LOAD_GAME
    end
    local function address_title(address)
        if not address or address == "" or address == "auto" then return "Friend's Address: Automatic" end
        return "Friend's Address: " .. address
    end
    local function use_copied_address()
        local address = print("__AmalurCoop:useclipboard")
        menu.m_button_tree:change_button_title(address_id, address_title(address))
        refresh_status(address == "auto" and "Searching finds your friend. Copy an address to use it instead." or "Join will use " .. tostring(address))
    end
    -- Both choices are offered for Host and Join: nobody needs a save first.
    local function characters(base, start)
        local has_save = SAVE_RESTORE.get_most_recent_save_slot() ~= nil
        return {
            { id_string = base + 1, title = "New Character", override = function() start(NEW_GAME) end,
              description = "Create a new character and play with friends.", children = {} },
            { id_string = base + 2, title = "Existing Character", override = function() start(LOAD_GAME) end,
              description = "Choose one of your saved characters.", disabled = not has_save, children = {} },
            { id_string = base + 3, title = "Continue Last Save", override = function() start("continue") end,
              description = "Play the character you used last.", disabled = not has_save, children = {} }
        }
    end
    -- Module children go through build_tree, which supplies parent/root links
    -- and controller navigation metadata for every Host/Join leaf.
    -- loadstring inherits the main_menu module environment in this VM.
    -- button_tree resolves module names in _G, not in main_menu's fields.
    _G.amalur_coop_menu = { button_tree_callback = function() end }
    _G.amalur_coop_menu.get_button_tree_info = function()
        local join_children = characters(0x414360, join)
        table.insert(join_children, { id_string = address_id, title = address_title(print("__AmalurCoop:address")), override = use_copied_address,
            description = "Works by itself on Radmin VPN or a home network. If not, copy your friend's address and select this.", children = {} })
        return {
            id_string = multiplayer_id,
            title = "Multiplayer",
            description = "Choose a session and the character save you want to play.",
            extra_wins = {},
            children = {
                { id_string = host_id, title = "Host", extra_wins = {},
                  description = "Start a game that friends can join.", children = characters(0x414350, host) },
                { id_string = join_id, title = "Join", extra_wins = {},
                  description = "Join a friend over Radmin VPN or your home network.", children = join_children },
                { id_string = status_id, title = status, disabled = true, children = {} }
            }
        }
    end
    menu.get_button_tree_info = function(...)
        local root = original_info(...)
        root.children = root.children or {}
        table.insert(root.children, 1, { module = "amalur_coop_menu" })
        return root
    end
    -- Unattended tests only: empty for players.
    local auto = print("__AmalurCoop:auto")
    local auto_ticks = 0
    menu.on_update_event = function(...)
        if original_update then original_update(...) end
)AmalurLua"
#ifdef AMALUR_TEST_HOOKS
R"AmalurLua(
        if auto == "menu" then
            local source = print("__AmalurCoop:lua")
            if source and source ~= "" then
                local chunk, problem = loadstring(source)
                local ok, result = false, problem
                if chunk then ok, result = pcall(chunk) end
                print("__AmalurCoop:note:LUA " .. tostring(ok) .. " " .. string.sub(tostring(result), 1, 440))
            end
        end
)AmalurLua"
#endif
R"AmalurLua(
        if auto and auto ~= "" and auto ~= "menu" and menu.m_button_tree then
            auto_ticks = auto_ticks + 1
            if auto_ticks == 90 then
                if auto == "host" then host() elseif string.sub(auto, 1, 4) == "join" then join() end
                save_pending = false
                local ok, err = pcall(function()
                    local slot = tonumber(print("__AmalurCoop:slot"))
                    print("__AmalurCoop:note:most recent " .. tostring(SAVE_RESTORE.get_most_recent_save_slot()) .. " chosen " .. tostring(slot))
                    if slot then
                        SAVE_RESTORE.get_most_recent_save_slot = function() return slot end
                        menu.m_most_recent_save_slot = slot
                    end
                    menu.continue_last_save()
                end)
                if not ok then print("__AmalurCoop:error:Unattended Continue: " .. string.sub(tostring(err), 1, 350)) end
            end
        end
        install_labels()
        if save_pending then
            local target = save_pending
            save_pending = false
            local ok, err = pcall(function()
                if target == "continue" then menu.continue_last_save() else open_native(target) end
            end)
            if not ok then
                refresh_status("Could not open that menu. Go back and use New Game or Load Game.")
                print("__AmalurCoop:error:Character choice: " .. string.sub(tostring(err), 1, 350))
            end
        end
        ticks = ticks + 1
        if ticks >= 60 then
            ticks = 0
            local next_status = print("__AmalurCoop:status")
            if next_status and next_status ~= status then refresh_status(next_status) end
        end
    end
    menu.amalur_coop_installed = true
    print("__AmalurCoop:ready")
end
end)
if not installed then print("__AmalurCoop:error:" .. string.sub(tostring(install_error), 1, 450)) end

-- Reuse the native target-window art and projection, with independent ownership.
-- Names arrive as hex data, never executable Lua or format strings.
install_labels = function()
    -- Never require gameplay UI from main_menu. player_hud_bars itself imports
    -- InGameUIStartup and initializes module state; the game owns that order.
    local hud = rawget(_G, "player_hud_bars")
    local layers = rawget(_G, "ui_layers_win")
    -- The game loads target_win only when the player first targets something.
    -- Waiting for that hid every multiplayer health bar until a fight began.
    if hud and hud.m_inited and layers and not rawget(_G, "target_win") and not hud.amalur_coop_target_tried then
        hud.amalur_coop_target_tried = true
        pcall(require, "target_win")
    end
    local target = rawget(_G, "target_win")
    if not hud or not target or not layers or not hud.m_inited or
        type(hud.on_update_event) ~= "function" or
        type(target.on_update_event) ~= "function" or
        type(layers.get_layer) ~= "function" then return end
    if hud.amalur_coop_labels then return end
local hud_ok, hud_error = pcall(function()
    local plates, owned = {}, {}
    local errors = 0
    local disabled = false
    local function remove(id)
        local p = plates[id]
        if p then
            pcall(WINDOW.destroy_window, p.win)
            owned[p.win] = nil
            plates[id] = nil
        end
    end
    local target_update = _G.target_win.on_update_event
    _G.target_win.on_update_event = function(win, ...)
        if owned[win] then return end
        return target_update(win, ...)
    end
    local function find(win, id)
        return WINDOW.find_window(win, id, -1, true)
    end
    local function make(id)
        -- The second argument selects the root in the UI asset, not a unique
        -- instance name. Match the native target manager's TARGET_WIN root.
        local win = WINDOW.create_window(UIXML_ID("target_win"), "TARGET_WIN",
            _G.ui_layers_win.get_layer(1587739))
        assert(win, "could not create multiplayer nameplate")
        local p = { win = win }
        plates[id], owned[win] = p, true
        p.health = find(win, 12616982)
        p.left, p.right = find(win, 6749201), find(win, 8078322)
        -- 5529537 is the wide name line above the health arc. The remaining
        -- groups are finisher, stealth, shield and status art.
        p.label = WINDOW.find_static_type(win, 1221325, 5529537, -1, true)
        assert(p.health and p.left and p.right and p.label, "multiplayer nameplate components unavailable")
        for _, child in ipairs({25032099,14853449,6926958,20711399,7033804}) do
            local item = find(win, child)
            if item then WINDOW.set_visible(item, false) end
        end
        WINDOW.set_visible(p.label, true)
        return p
    end
    local function update()
        local data = print("__AmalurCoop:labels") or ""
        if data == "!" then return end -- transient bridge contention
        if data == "" then
            local stale = {}; for id in pairs(plates) do table.insert(stale,id) end
            for _, id in ipairs(stale) do remove(id) end
            return -- no gameplay name lookup or native UI work without peers
        end
        local player = get_player()
        if player and ACTOR.is_valid(player) then
            local name = PLAYER.get_player_name()
            if type(name) == "string" and #name > 0 and #name < 96 then
                print("__AmalurCoop:name:" .. name)
            end
        end
        local seen = {}
        for id, x, y, z, hp, maximum, encoded in string.gmatch(data,
            "(%d+)|([^|]+)|([^|]+)|([^|]+)|(%d+)|(%d+)|([%x]+)\n") do
            x, y, z, hp, maximum = tonumber(x), tonumber(y), tonumber(z), tonumber(hp), tonumber(maximum)
            if x and y and z and hp and maximum then
                seen[id] = true
                local sx, sy = WINDOW.world_to_screen(x, y, z)
                local visible = sx and sy and sx >= 0 and sy >= 0 and
                    sx < WINDOW.get_screen_width() and sy < WINDOW.get_screen_height()
                local p = plates[id]
                if visible then
                    p = p or make(id)
                    local name = string.gsub(encoded, "%x%x", function(pair) return string.char(tonumber(pair,16)) end)
                    if name ~= p.name then
                        WINDOW.set_label_text(p.label, name)
                        p.name = name
                    end
                    WINDOW.set_visible(p.health, maximum > 0)
                    local percent = maximum > 0 and math.max(0, math.min(100, hp * 100 / maximum)) or 0
                    WINDOW.set_percent_filled(p.left, percent)
                    WINDOW.set_percent_filled(p.right, percent)
                    WINDOW.move(p.win, sx - WINDOW.get_width(p.win) / 2, sy)
                    WINDOW.set_visible(p.win, true)
                elseif p then WINDOW.set_visible(p.win, false) end
            end
        end
        local stale = {}
        for id in pairs(plates) do if not seen[id] then table.insert(stale,id) end end
        for _, id in ipairs(stale) do remove(id) end
    end
    local original = hud.on_update_event
    hud.on_update_event = function(...)
        if original then original(...) end
        if disabled then return end
        local ok, err = pcall(update)
        if not ok then
            local ids = {}; for id in pairs(plates) do table.insert(ids,id) end
            for _, id in ipairs(ids) do remove(id) end
            if errors < 3 then print("__AmalurCoop:error:Nameplates: " .. string.sub(tostring(err),1,400)) end
            errors = errors + 1
            -- Do not create/destroy a failing native window on every HUD tick.
            -- Keep the original HUD running; reset on the next game launch.
            disabled = true
        end
    end
    hud.amalur_coop_labels = true
    hud.amalur_coop_plates = plates
end)
if not hud_ok then print("__AmalurCoop:error:Nameplates install: " .. string.sub(tostring(hud_error),1,400)) end
end
_G.amalur_coop_install_labels = install_labels
install_labels()
)AmalurLua";

// Runs only after the game's original HUD module has loaded naturally.
inline constexpr char kMultiplayerHudScript[] = R"AmalurHud(
local hud = rawget(_G, "player_hud_bars")
if hud and not hud.amalur_coop_bootstrap and type(hud.on_update_event) == "function" then
    local original = hud.on_update_event
    hud.on_update_event = function(...)
        original(...)
)AmalurHud"
#ifdef AMALUR_TEST_HOOKS
R"AmalurHud(
        print("__AmalurCoop:camtick")
        local tick = rawget(_G, "COOP_TICK")
        if tick then
            local ok, problem = pcall(tick, tonumber(print("__AmalurCoop:clock")))
            if not ok then _G.COOP_TICK = nil print("__AmalurCoop:note:TICK " .. string.sub(tostring(problem), 1, 300)) end
        end
        local source = print("__AmalurCoop:lua")
        if source and source ~= "" then
            local chunk, problem = loadstring(source)
            local ok, result = false, problem
            if chunk then ok, result = pcall(chunk) end
            print("__AmalurCoop:note:LUA " .. tostring(ok) .. " " .. string.sub(tostring(result), 1, 440))
        end
)AmalurHud"
#endif
R"AmalurHud(
        local experience = tonumber(print("__AmalurCoop:experience") or "")
        if experience then
            -- The last two steps of the game's own check_for_xp.
            local ok, problem = pcall(function()
                local bonus = Player.calculate_additional_experience_from_twists_and_entitlements(experience)
                Player.gain_slotted_wisp_experience(experience + (tonumber(bonus) or 0))
            end)
            if not ok then print("__AmalurCoop:error:Shared experience: " .. string.sub(tostring(problem), 1, 350)) end
        end
        if not hud.amalur_coop_labels then
            local install = rawget(_G, "amalur_coop_install_labels")
            if install then install() end
        end
        local session = rawget(_G, "amalur_coop_session")
        if session then session.tick()
        elseif not hud.amalur_coop_session_tried then
            hud.amalur_coop_session_tried = true
            local chunk, problem = loadstring(print("__AmalurCoop:pausescript"))
            local ok = false
            if chunk then ok, problem = pcall(chunk) end
            if not ok then print("__AmalurCoop:error:Session script: " .. string.sub(tostring(problem), 1, 350)) end
        end
    end
    hud.amalur_coop_bootstrap = true
end
)AmalurHud";
