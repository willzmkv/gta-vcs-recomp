-- HUD-VI: health, armour, stars, ammo, weapon and money in the manner of GTA VI's HUD, drawn over VCS's own.
-- An example of a HUD mod in Lua (docs/MODS.md "HUD mods in Lua"). Its measures follow the GTA6 HUD mod for San Andreas;
-- none of its files are here. Optional, in the mod's folder: fonts/label.ttf, fonts/money.ttf, icons/<name>.png.
-- Lengths are pixels of a 1080 line screen, from the left edge (bars) or from the right one (the column).

local KX, KY = 480 / 1080, 448 / 1080 -- to the HUD's 640x448
local W = 1920
local UNIT = 19.2
local MARGIN_LEFT, MARGIN_RIGHT = 0.01755 * W, 0.0172 * W

local COLOUR = {
    health = {245, 172, 198}, armour = {170, 198, 236}, lost = {200, 58, 62}, plate = {31, 26, 29},
    star = {242, 242, 240}, ammo = {240, 240, 236}, clip = {168, 168, 166}, money = {244, 244, 242}, broke = {118, 116, 120},
}

settings.register({
    {key = "bars", label = "Health and armour bars", type = "toggle", default = "on"},
    {key = "always", label = "Bars always shown", type = "toggle", default = "off",
     help = "Off: they show for three seconds after a change, and when health is low."},
    {key = "stars", label = "Wanted stars", type = "toggle", default = "on"},
    {key = "weapon", label = "Weapon and ammo", type = "toggle", default = "on"},
    {key = "money", label = "Money", type = "toggle", default = "on", help = "It shows for a moment after it changes."},
    {key = "clock", label = "The game's clock", type = "toggle", default = "off"},
})
local function on(key) return settings.get(key) == "1" end

local FONT = fs.exists("fonts/label.ttf") and "fonts/label.ttf" or nil
local MONEY_FONT = fs.exists("fonts/money.ttf") and "fonts/money.ttf" or FONT

-- VCS's weapon types; those without a picture keep the game's own icon and count
local ICONS = {
    [1] = "brassknuckle", [2] = "knifecur", [3] = "golfclub", [4] = "nitestick", [5] = "knifecur", [6] = "bat",
    [10] = "katana", [11] = "chnsaw", [12] = "grenade", [13] = "grenade", [14] = "satchel", [16] = "teargas",
    [17] = "molotov", [19] = "colt45", [20] = "desert_eagle", [21] = "chromegun", [22] = "shotgspa", [23] = "sawnoff",
    [24] = "micro_uzi", [25] = "tec9", [26] = "micro_uzi", [27] = "mp5lng", [28] = "m4", [29] = "ak47", [30] = "sniper",
    [31] = "sniper", [32] = "rocketla", [33] = "flame", [35] = "minigun", [38] = "camera",
}
local icons = {} -- type -> {file, width, height}, or false
local function icon(kind)
    if icons[kind] == nil then
        local file = ICONS[kind] and "icons/" .. ICONS[kind] .. ".png"
        local w, h
        if file and fs.exists(file) then w, h = hud.image_size(file) end
        icons[kind] = w and {file, w, h} or false
    end
    return icons[kind]
end

local function clamp(v) return v < 0 and 0 or v > 1 and 1 or v end
local function look(colour, alpha, anchor, more)
    local t = more or {}
    t.r, t.g, t.b, t.a, t.anchor = colour[1], colour[2], colour[3], 255 * clamp(alpha), anchor
    return t
end
local function right(x) return 640 - x * KX end -- x from the right edge

local function shape(points, x, y, size, colour, alpha, anchor)
    local at = {}
    for i = 1, #points, 2 do
        at[i], at[i + 1] = x + points[i] * size * KX, (y + points[i + 1] * size) * KY
    end
    hud.poly(at, look(colour, alpha, anchor))
end

local HEART, SHIELD, STAR = {}, {-0.8, -0.75, 0, -1, 0.8, -0.75, 0.75, 0.1, 0.45, 0.65, 0, 1, -0.45, 0.65, -0.75, 0.1}, {}
for i = 0, 23 do
    local t = (i + 0.5) / 24 * 2 * math.pi
    HEART[#HEART + 1] = math.sin(t) ^ 3
    HEART[#HEART + 1] = -(13 * math.cos(t) - 5 * math.cos(2 * t) - 2 * math.cos(3 * t) - math.cos(4 * t)) / 16
end
for i = 0, 9 do
    local r, a = i % 2 == 0 and 1 or 0.382, i * math.pi / 5 - math.pi / 2
    STAR[2 * i + 1], STAR[2 * i + 2] = math.cos(a) * r, math.sin(a) * r
end

-- ---- health and armour ----
local function bar(kind, colour, points, ticks)
    return {kind = kind, colour = colour, points = points, ticks = ticks, seen = nil, shown = 0, alpha = 0, idle = 100, hitAt = -10, from = 0, to = 0}
end
local health, armour = bar("health", COLOUR.health, HEART, true), bar("armour", COLOUR.armour, SHIELD, false)
local fullest = 100

local function follow(b, value, dt, now, keep)
    if not b.seen then b.seen, b.shown = value, value end
    if math.abs(value - b.seen) > 0.0015 then
        b.idle = 0
        if value < b.seen then -- what a hit took stays lit; hits close together make one slice
            b.from = now - b.hitAt < 0.74 and math.max(b.from, b.seen) or b.seen
            b.hitAt = now
        end
        b.to, b.seen = value, value
    elseif keep then
        b.idle = 0
    else
        b.idle = b.idle + dt
    end
    b.alpha = clamp(b.alpha + (b.idle < 3 and 40 or -2.2) * dt)
    b.shown = b.shown + (value - b.shown) * (1 - math.exp(-dt / 0.06))
end

-- Side by side, where the San Andreas mod stacks them: a second row would cover the game's help texts
local function drawBar(b, column, length, now)
    if b.alpha <= 0.01 then return end
    local alpha = b.alpha
    if b.kind == "health" and b.seen <= 0.3 then
        local low = 1 - clamp(b.seen / 0.3)
        alpha = alpha * (1 - (math.sin((low * 5 + 3.2) * now) * 0.5 + 0.5) * low * 0.45)
    end
    local r = UNIT * 1.17 / 2
    local y = 0.0308 * 1080 + r
    local left = MARGIN_LEFT + column * (2 * r + UNIT * 0.285 + length + 0.016 * 1080)
    local cx = left + r
    hud.circle(cx * KX, y * KY, r * KY, look({41, 32, 8}, alpha, "left"))
    hud.circle(cx * KX, y * KY, r * 0.93 * KY, look({49, 48, 49}, alpha, "left"))
    shape(b.points, cx * KX, y, r * 0.55, b.colour, alpha, "left")
    local x, h = left + 2 * r + UNIT * 0.285, UNIT * 0.626
    local function slab(from, to, colour, a, grow)
        grow = grow or 0
        hud.rect((x + from - grow) * KX, (y - h / 2 - grow) * KY, (to - from + 2 * grow) * KX, (h + 2 * grow) * KY, look(colour, a, "left"))
    end
    slab(0, length, COLOUR.plate, alpha * 0.95, 1.25)
    slab(0, length, {b.colour[1] * 0.3 + 20, b.colour[2] * 0.3 + 21, b.colour[3] * 0.3 + 22}, alpha)
    slab(0, length * clamp(b.shown), b.colour, alpha)
    local since = now - b.hitAt
    if since < 0.74 and b.from > b.to then
        slab(length * clamp(b.to), length * clamp(b.from), COLOUR.lost, alpha * (since < 0.32 and 1 or 1 - (since - 0.32) / 0.42))
    end
    if b.ticks then
        local at, half = UNIT * 2.9, UNIT * 0.087
        slab(at - half * 1.5, at + half * 1.5, {31, 26, 29}, alpha)
        slab(at - half * 0.5, at + half * 0.5, {255, 255, 255}, alpha)
    end
end

-- ---- the column at the right: stars, ammo, weapon, money ----
local fade = {stars = 0, ammo = 0, weapon = 0, money = 0}
local place = {stars = 31.4, ammo = 31.4, weapon = 31.4, money = 31.4} -- a part that fades out stays where it was
local stars, starsWere, starsAt = 0, 0, -10
local held = {}
local cash, cashFrom, cashAt = nil, 0, -10

local function part(name, wanted, dt, y, height, gap)
    fade[name] = clamp(fade[name] + (wanted and dt or -dt) / 0.12)
    if not wanted then return y end
    place[name] = y
    return y + height + gap
end

local function drawStars(now)
    local size = UNIT * 1.271
    local blink = now - starsAt < 2 and math.floor((now - starsAt) / 0.45) % 2 == 0
    for i = 0, 5 do
        local x = right(MARGIN_RIGHT + size / 2 + i * (UNIT * 0.6525 + size))
        local y = place.stars + size * 0.53
        if i < stars and not (blink and i >= starsWere) then
            shape(STAR, x + 1.5 * KX, y + 1.5, size * 0.47, {0, 0, 0}, fade.stars * 0.6, "right")
            shape(STAR, x, y, size * 0.47, COLOUR.star, fade.stars, "right")
        else
            shape(STAR, x, y, size * 0.47, {0, 0, 0}, fade.stars * 0.33, "right")
        end
    end
end

local function text(x, y, str, size, colour, alpha, font)
    hud.text(right(x), y * KY, str, look(colour, alpha, "right", {size = size * KY, align = "right", font = font}))
end

local function grouped(n)
    local s = tostring(math.abs(n)):reverse():gsub("(%d%d%d)", "%1,"):reverse():gsub("^,", "")
    return (n < 0 and "-$" or "$") .. s
end

local last
hud.with_game(true)
events.on("frame", function()
    local now = clock.ms() / 1000
    local dt = last and now - last or 0
    last = now
    if dt < 0 or dt > 1 then -- a save was loaded: nothing of before counts
        health.seen, armour.seen, cash, stars, starsWere = nil, nil, nil, 0, 0
        health.hitAt, armour.hitAt, starsAt, cashAt = -10, -10, -10, -10
        dt = 0
    end
    dt = math.min(dt, 0.1)

    local bars = on("bars")
    hud.hide("health", bars)
    hud.hide("armour", bars)
    hud.hide("clock", not on("clock"))
    if bars then
        local hp, ap = player.health(), player.armour()
        fullest = math.max(fullest, hp, ap)
        follow(health, hp / fullest, dt, now, on("always") or hp <= 30)
        follow(armour, ap / fullest, dt, now, on("always") and ap > 0)
        local length = UNIT * 5.8 * fullest / 100
        drawBar(health, 0, length, now)
        drawBar(armour, 1, length, now)
    end

    local y = 31.4
    local wantStars = on("stars")
    hud.hide("wanted", wantStars)
    local level = wantStars and player.wanted() or 0
    if level > stars then starsWere, starsAt = stars, now end
    if level > 0 or stars == 0 then stars = level end -- the last ones fade out as they were
    y = part("stars", level > 0, dt, y, UNIT * 1.271, 14.2)
    if fade.stars > 0 then drawStars(now) elseif level == 0 then stars = 0 end

    local kind, slot, clip, total = player.weapon()
    local pic = on("weapon") and kind and icon(kind)
    hud.hide("weapon", on("weapon") and (kind == nil or kind == 0 or pic ~= false))
    if pic then
        local scale = math.min(math.sqrt(4586.4 / (pic[2] * pic[3])), 155 / pic[2], 50 / pic[3])
        held.file, held.w, held.h = pic[1], pic[2] * scale, pic[3] * scale
        local reserve = total - clip
        if slot <= 1 or slot == 9 or total >= 25000 then held.count = nil
        elseif slot == 2 or clip == total and slot == 7 then held.count, held.clip = tostring(total), nil
        else held.count, held.clip = tostring(reserve), tostring(clip) end
    end
    y = part("ammo", pic and held.count ~= nil, dt, y, 22, 15.9)
    y = part("weapon", pic and true, dt, y, 50, 11.9)
    if on("weapon") and pic == false and kind ~= 0 then y = 205 end -- below the game's own icon
    if fade.ammo > 0 and held.count then
        local str = held.clip and held.clip .. " / " .. held.count or held.count
        text(MARGIN_RIGHT, place.ammo - 4, str, 30, COLOUR.ammo, fade.ammo, FONT)
    end
    if fade.weapon > 0 and held.file then
        local x, top = right(MARGIN_RIGHT + held.w), place.weapon + (50 - held.h) / 2
        hud.image(held.file, x + 1.5 * KX, (top + 1.5) * KY, held.w * KX, held.h * KY, look({0, 0, 0}, fade.weapon * 0.6, "right"))
        hud.image(held.file, x, top * KY, held.w * KX, held.h * KY, look({255, 255, 255}, fade.weapon, "right"))
    end

    local wantMoney = on("money")
    hud.hide("money", wantMoney)
    if wantMoney then
        local amount = player.money()
        cash = cash or amount
        local shown = math.floor(cashFrom + (cash - cashFrom) * clamp((now - cashAt) / 0.3) + 0.5)
        if amount ~= cash then
            cashFrom = now - cashAt < 0.3 and shown or cash
            cash, cashAt, shown = amount, now, cashFrom
        end
        part("money", now - cashAt < 3.5, dt, y, 0, 0)
        if fade.money > 0 then
            text(MARGIN_RIGHT, place.money, grouped(shown), 38, cash < 1 and COLOUR.broke or COLOUR.money, fade.money, MONEY_FONT)
        end
    end
end)
