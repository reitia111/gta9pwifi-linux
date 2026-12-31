-- mpv has no media control on this tablet, so the lock screen cannot pause it. This pauses a video when the session
-- locks. Music goes on, and nothing starts again by itself. Belongs in /etc/mpv/scripts/.

local utils = require("mp.utils")

local function is_locked()
    local seat = utils.subprocess({
        args = { "loginctl", "show-seat", "seat0", "-p", "ActiveSession", "--value" },
        cancellable = false,
        capture_stdout = true,
    })
    local s = seat.status == 0 and seat.stdout:match("^%s*(.-)%s*$") or ""
    if s == "" then return false end

    local hint = utils.subprocess({
        args = { "loginctl", "show-session", s, "-p", "LockedHint", "--value" },
        cancellable = false,
        capture_stdout = true,
    })
    return hint.status == 0 and hint.stdout:match("^%s*(.-)%s*$") == "yes"
end

local was_locked = is_locked()
mp.add_periodic_timer(1, function()
    local locked = is_locked()
    local just_locked = locked and not was_locked
    was_locked = locked
    local picture = mp.get_property_native("current-tracks/video")
    if just_locked and picture and not picture.albumart then
        mp.set_property_native("pause", true)
    end
end)
