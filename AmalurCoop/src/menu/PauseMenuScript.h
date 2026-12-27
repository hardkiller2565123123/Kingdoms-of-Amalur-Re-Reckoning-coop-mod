#pragma once

// Loaded once by the HUD script. Adds "Multiplayer" to the host's pause menu
// (never a guest's), "Respawn" to its death screen, and runs the small per-frame jobs that
// need game script functions. Every engine call here is one the game's own
// scripts make; failures switch the feature off and leave the menus alone.
inline constexpr char kPauseMenuScript[] = R"AmalurPause(
local S = { errors = 0, moved = false, frame = 0, button_tree_callback = function() end }
_G.amalur_coop_session = S
-- Never name a local after an engine table (PLAYER, ACTOR, ...): it hides it.
local ROOT, PVP, NAMES, MESSAGES, STOP, STATUS, PERSON =
    0x414320, 0x414321, 0x414322, 0x414323, 0x414324, 0x414328, 0x414400
local RESPAWN, ADDRESS = 0x414340, 0x414329

local function ask(command) return print("__AmalurCoop:" .. command) or "" end
local function decode(hex)
    return (string.gsub(hex, "%x%x", function(pair) return string.char(tonumber(pair, 16)) end))
end
local function read()
    local state = { players = {} }
    for line in string.gmatch(ask("menu"), "[^\n]+") do
        if not state.mode then
            local mode, pvp, names, messages, saved, wins = string.match(line, "^(%a+)|(%d)|(%d)|(%d)|(%d)|(%d+)$")
            state.mode, state.pvp, state.names, state.messages = mode or "offline", pvp == "1", names == "1", messages == "1"
            state.saved, state.wins = saved == "1", wins
        else
            local id, where, hp, maximum, ping, wins, name = string.match(line, "^(%d+)|(%a+)|(%d+)|(%d+)|(%d+)|(%d+)|(%x+)$")
            if id then table.insert(state.players, { id = id, where = where, hp = hp, max = maximum, ping = ping, wins = wins, name = decode(name) }) end
        end
    end
    state.mode = state.mode or "offline"
    return state
end
local function visible(module) return module and module.m_window and WINDOW.is_visible(module.m_window) end
local function on(value) return value and "On" or "Off" end
local function player_title(p)
    if p.where == "loading" then return p.name .. " (loading)" end
    if p.where == "away" then return p.name .. " (another area)" end
    return p.name .. " (" .. p.hp .. "/" .. p.max .. ")"
end
local function status_title(state)
    local count = #state.players + 1
    local text = count .. (count == 1 and " player" or " players")
    if state.pvp then text = text .. ", " .. state.wins .. (state.wins == "1" and " win" or " wins") end
    return text
end
-- The tree is rebuilt only while closed; an open one is retitled in place.
local function shape(state)
    local text = state.mode
    for _, p in ipairs(state.players) do text = text .. "," .. p.id end
    return text
end
local function retitle(state)
    local tree = ledger_win.m_button_tree
    if not tree or state.mode ~= "host" or S.built ~= shape(state) then return end
    local function set(id, title) pcall(tree.change_button_title, tree, id, title) end
    set(STATUS, status_title(state)); set(PVP, "PvP: " .. on(state.pvp))
    set(NAMES, "Player Names: " .. on(state.names)); set(MESSAGES, "Messages: " .. on(state.messages))
    for index, p in ipairs(state.players) do set(PERSON + index * 16, player_title(p)) end
end
local function toggle(name, field)
    return function()
        local state = read()
        ask("set:" .. name .. ":" .. (state[field] and "0" or "1"))
        retitle(read())
    end
end
local function leaf(id, title, action, description, disabled)
    return { id_string = id, title = title, override = action, description = description, disabled = disabled, children = {} }
end
S.get_button_tree_info = function()
    local state = read()
    local children = {}
    for index, p in ipairs(state.players) do
        local id, name, base = p.id, p.name, PERSON + index * 16
        table.insert(children, { id_string = base, title = player_title(p), description = "Travel, bring over or remove this player.",
            extra_wins = {}, children = {
                leaf(base + 1, "Go to " .. name, function() S.travel = id; S.close() end, "Travel to this player."),
                leaf(base + 2, "Bring Here", function()
                    S.notice(ask("bring:" .. id) == "1" and "Bringing " .. name .. " to you" or name .. " is still loading"); S.close()
                end, "Bring this player to you."),
                leaf(base + 3, "Kick", function() ask("kick:" .. id); S.close() end, "Remove this player from your game.") } })
    end
    table.insert(children, leaf(PVP, "PvP: " .. on(state.pvp), toggle("pvp", "pvp"), "Players can fight each other."))
    table.insert(children, leaf(NAMES, "Player Names: " .. on(state.names), toggle("names", "names"), "Names and health above players."))
    table.insert(children, leaf(MESSAGES, "Messages: " .. on(state.messages), toggle("messages", "messages"), "Tell you who joins, leaves or falls."))
    table.insert(children, leaf(STOP, "Stop Hosting", function() ask("leave"); S.notice("You stopped hosting"); S.close() end, "Close your game to friends."))
    table.insert(children, leaf(STATUS, status_title(state), nil, nil, true))
    local address = ask("myaddress")
    if address ~= "" then table.insert(children, leaf(ADDRESS, "Your Address: " .. address, nil, nil, true)) end
    return { id_string = ROOT, title = "Multiplayer", description = "Players, PvP and session options.", extra_wins = {}, children = children }
end
S.close = function() pcall(ledger_win.force_close) end
S.notices = {}
S.notice = function(text) table.insert(S.notices, text) end
)AmalurPause"
R"AmalurPause(
local function install_pause()
    local ledger = rawget(_G, "ledger_win")
    if S.pause or not ledger or type(ledger.get_button_tree_info) ~= "function" then return end
    S.pause = true
    local original = ledger.get_button_tree_info
    ledger.get_button_tree_info = function(...)
        local root = original(...)
        local state = read()
        S.built = shape(state)
        if state.mode ~= "host" then return root end
        table.insert(root.children, 1, { module = "amalur_coop_session" })
        return root
    end
end
local function respawn()
    local player = get_player()
    ACTOR.resurrect_actor(player)
    ACTOR.modify_health(player, ACTOR.get_max_health(player))
    resurrection_alert.set_window_visible(false)
    ask("respawned")
end
local function install_respawn()
    local alert = rawget(_G, "resurrection_alert")
    if S.death or not alert or type(alert.get_button_tree_info) ~= "function" then return end
    S.death = true
    local original = alert.get_button_tree_info
    alert.get_button_tree_info = function(...)
        local root = original(...)
        if S.online then table.insert(root.children, 1, leaf(RESPAWN, "Respawn", respawn, "Get up and rejoin your friends.")) end
        return root
    end
end
local function report_place(player)
    -- Any named place close by lets a friend travel here from another area.
    for _, range in ipairs({ 1500, 4000, 9000 }) do
        for _, place in pairs(ACTOR.get_locs_around_object(player, range) or {}) do
            local id = ACTOR.get_gor(place)
            if id then ask("place:" .. tostring(id)); return end
        end
    end
end
-- The game's own discovery banner, without its "New Location" heading.
-- Its animation shows every part again, so the heading is moved, not hidden.
local function heading(shown)
    if S.moved == not shown then return end
    local label = WINDOW.get_child_at(location_alert.m_ui.anim_wins.top_text, 0)
    if label then WINDOW.move_offset(label, 0, shown and 3000 or -3000); S.moved = not shown end
end
S.show = function(text)
    local banner = rawget(_G, "location_alert")
    if not banner or not banner.m_inited or visible(banner) then return false end
    banner.set_main_text(text); heading(false); S.borrowed = true
    banner.set_window_visible(true)
    return true
end
local function show_notices()
    if visible(rawget(_G, "location_alert")) then return end
    if S.borrowed then S.borrowed = false; heading(true); return end
    local text = S.notices[1] or ask("notice")
    if text ~= "" then
        S.show(text)
        if text == S.notices[1] then table.remove(S.notices, 1) end
    end
end
local function jobs()
    install_pause(); install_respawn(); S.install_targets()
    local player = get_player()
    if not player or not ACTOR.is_valid(player) or GAME.is_region_transition_in_progress() then return end
    local ledger = rawget(_G, "ledger_win")
    local open = visible(ledger)
    -- The host asked for this player. It waits while a new character is still
    -- being created or a cinematic plays.
    local ready = PLAYER.get_player_name() and not GAME.is_cinematic_playing()
    if ready and not S.travel and S.frame % 10 == 5 and ask("summoned") == "1" then S.travel = "1"; if open then S.close() end end
    if S.travel and not open and (not S.held or S.frame % 20 == 0) then
        local id = S.travel; S.travel = nil
        local place = ask("goto:" .. id)
        if place == "wait" then
            if not S.held then S.notice("You will travel as soon as this area has loaded") end
            S.travel = id; S.held = true
            return
        end
        S.held = nil
        if place == "unavailable" then S.notice("That player is still loading")
        elseif place ~= "near" then PORTAL.fast_travel(place) end
        return
    end
    if S.frame % 20 == 0 then
        local state = read()
        S.online = state.mode ~= "offline"
        if ledger and S.pause and ledger.m_inited then
            if open then retitle(state)
            elseif S.built ~= shape(state) then ledger.build_button_tree() end
        end
        local alert = rawget(_G, "resurrection_alert")
        if alert and S.death and alert.m_inited and S.death_online ~= S.online and not visible(alert) then
            S.death_online = S.online; alert.build_button_tree()
        end
        -- Reviving somebody before the game's death screen is up leaves them on
        -- the ground with full health once it does open. Wait for it (or a few
        -- seconds at most), and let a player caught that way die properly first.
        local dead = ACTOR.is_dead(player)
        S.waited = dead and ask("respawn") == "1" and (S.waited or 0) + 1 or 0
        if S.waited > 0 and (visible(alert) or S.waited > 12) then S.waited = 0; respawn() end
        S.stuck = S.online and not dead and visible(alert) and (S.stuck or 0) + 1 or 0
        if S.stuck >= 3 then S.stuck = 0; S.revive = true; ACTOR.modify_health(player, -999999)
        elseif S.revive and dead then S.revive = nil; respawn() end
        show_notices()
    end
    if S.online and S.frame % 300 == 1 then
        local name = PLAYER.get_player_name()
        if type(name) == "string" and #name > 0 and #name < 96 then ask("name:" .. name) end
        report_place(player)
    end
end
-- Friends have their own nameplate; keep the game's enemy label, stealth and
-- finisher prompts off them.
local function install_targets()
    local manager = rawget(_G, "target_win_manager")
    if S.targets == manager or not manager then return end
    S.targets = manager
    for _, name in ipairs({ "create_bar", "add_or_refresh_bar" }) do
        local original = manager[name]
        if type(original) == "function" then
            manager[name] = function(object, ...)
                if object and ask("isfriend:" .. tostring(object)) == "1" then return end
                return original(object, ...)
            end
        end
    end
end
S.install_targets = install_targets
S.tick = function()
    S.frame = S.frame + 1
    if S.errors >= 5 then return end
    local ok, problem = pcall(jobs)
    if not ok then
        S.errors = S.errors + 1
        print("__AmalurCoop:error:Session menu: " .. string.sub(tostring(problem), 1, 400))
    end
end
)AmalurPause";
