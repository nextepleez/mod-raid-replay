-- RaidReplayUI: buttons and a player list for the mod-raid-replay server module.
-- Client 3.3.5a. Open with /replay.

local PREFIX = "RaidReplay"
local COMMAND_PREFIX = "AzerothCore"    -- the core runs commands sent on this addon channel, without any chat
local SKIP_SECONDS = 10
local SPEEDS = { 0.5, 1, 2, 4 }
local ROWS_PER_PAGE = 12
local LOG_KEEPS = 150                   -- the server sends as many lines at once
local FIGHT_ROWS = 13                   -- lines of the log or of the events that are visible at once
local ROW_HEIGHT = 30
local MAX_PLAYER_HEIGHT, MIN_PLAYER_HEIGHT = 28, 15

local CLASSES = {
    [1] = "WARRIOR", [2] = "PALADIN", [3] = "HUNTER", [4] = "ROGUE", [5] = "PRIEST",
    [6] = "DEATHKNIGHT", [7] = "SHAMAN", [8] = "MAGE", [9] = "WARLOCK", [11] = "DRUID",
}
local RESULTS = { [0] = "обірвано", [1] = "|cff40ff40убито|r", [2] = "|cffff6060вайп|r", [3] = "вручну" }

local BACKDROP = {
    bgFile = "Interface\\Buttons\\WHITE8X8",
    edgeFile = "Interface\\Tooltips\\UI-Tooltip-Border",
    tile = false, tileSize = 0, edgeSize = 14,
    insets = { left = 3, right = 3, top = 3, bottom = 3 },
}
local GROUND, BORDER = { 0.09, 0.067, 0.047, 0.93 }, { 0.72, 0.56, 0.32 }
local GOLD = { 1, 0.82, 0 }

local show = { active = false, position = 0, duration = 1, paused = true, rate = 1, followed = 0, selected = 0, players = {},
    moments = {}, log = {}, skip = 0, filter = 1, tab = "events" }
local recordings, page = {}, 1
local counter, dragging = 0, false
local bar, panel, list, fightPanel, marksPanel, recorder, viewersPanel, picker, access
local recording = { state = -1, startedAt = 0 }

---------------------------------------------------------------------------------------------------
-- Talking to the server

local function Command(text)
    counter = counter % 9999 + 1
    SendAddonMessage(COMMAND_PREFIX, string.format("i%04d%s", counter, text), "WHISPER", UnitName("player"))
end

local function Clock(milliseconds)
    local seconds = math.floor(milliseconds / 1000)
    return string.format("%d:%02d", math.floor(seconds / 60), seconds % 60)
end

local function Skip(milliseconds)
    return show.position + milliseconds
end

local function Seek(milliseconds)
    local target = math.max(0, math.min(milliseconds, show.duration))
    show.position = target
    Command("replay seek " .. math.floor(target / 1000))
end

---------------------------------------------------------------------------------------------------
-- Building blocks

-- Every panel can be dragged and stays there the next time.
local function RestorePlace(frame, name, ...)
    local place = RaidReplayUIDB and RaidReplayUIDB.layout and RaidReplayUIDB.layout[name]
    frame:ClearAllPoints()
    if place then
        frame:SetPoint(place[1], UIParent, place[2], place[3], place[4])
    else
        frame:SetPoint(...)
    end
end

local function SavePlace(frame, name)
    local point, _, relative, x, y = frame:GetPoint()
    RaidReplayUIDB = RaidReplayUIDB or {}
    RaidReplayUIDB.places = nil                         -- from an older look with other positions
    RaidReplayUIDB.layout = RaidReplayUIDB.layout or {}
    RaidReplayUIDB.layout[name] = { point, relative, x, y }
end

local function MakePanel(name, width, height)
    local frame = CreateFrame("Frame", name, UIParent)
    frame:SetWidth(width)
    frame:SetHeight(height)
    frame:SetFrameStrata("HIGH")
    frame:SetBackdrop(BACKDROP)
    frame:SetBackdropColor(GROUND[1], GROUND[2], GROUND[3], GROUND[4])
    frame:SetBackdropBorderColor(BORDER[1], BORDER[2], BORDER[3])
    frame:EnableMouse(true)
    frame:SetMovable(true)
    frame:SetClampedToScreen(true)
    frame:RegisterForDrag("LeftButton")
    frame:SetScript("OnDragStart", frame.StartMoving)
    frame:SetScript("OnDragStop", function(self)
        self:StopMovingOrSizing()
        SavePlace(self, name)
    end)
    frame:Hide()
    return frame
end

local function MakeButton(parent, width, label, hint, onClick)
    local button = CreateFrame("Button", nil, parent, "UIPanelButtonTemplate")
    button:SetWidth(width)
    button:SetHeight(22)
    button:SetText(label)
    button:SetScript("OnClick", onClick)
    button:SetScript("OnEnter", function(self)
        GameTooltip:SetOwner(self, "ANCHOR_BOTTOM")
        GameTooltip:SetText(hint)
        GameTooltip:Show()
    end)
    button:SetScript("OnLeave", function() GameTooltip:Hide() end)
    return button
end

local function MakeText(parent, font, justify)
    local text = parent:CreateFontString(nil, "OVERLAY", font)
    text:SetJustifyH(justify or "LEFT")
    return text
end

local function SetUsable(button, usable)
    if usable then button:Enable() else button:Disable() end
end

-- Play and pause signs are drawn from plain rectangles, so no font or client patch can spoil them.
local function DrawBar(button, x, width, height)
    local texture = button:CreateTexture(nil, "OVERLAY")
    texture:SetTexture(1, 0.82, 0, 1)
    texture:SetWidth(width)
    texture:SetHeight(height)
    texture:SetPoint("LEFT", button, "CENTER", x, 0)
    return texture
end

local function DrawTriangle(button, x, direction)
    local parts, width, height = {}, 9, 13
    for i = 0, width - 1 do
        local offset = direction > 0 and i or width - 1 - i
        parts[i + 1] = DrawBar(button, x + offset, 1, height * (1 - i / width))
    end
    return parts
end

local function SetShown(textures, shown)
    for _, texture in ipairs(textures) do
        if shown then texture:Show() else texture:Hide() end
    end
end

local function MakeIcon(parent, size)
    local icon = parent:CreateTexture(nil, "OVERLAY")
    icon:SetWidth(size)
    icon:SetHeight(size)
    icon:SetTexCoord(0.07, 0.93, 0.07, 0.93)            -- cuts off the built-in border
    icon:Hide()
    return icon
end

---------------------------------------------------------------------------------------------------
-- Panel on the right: the log of the chosen player and the events of the fight, one tab each.
-- All times here are positions in the fight, so pausing freezes them too.

local function CastProgress(cast)
    local left = math.max(cast.ends - show.position, 0) / math.max(cast.ends - cast.begins, 1)
    left = math.min(left, 1)
    return cast.channel and left or 1 - left
end

local function FormatNumber(number)
    local text, more = tostring(number), 1
    while more > 0 do text, more = string.gsub(text, "^(%d+)(%d%d%d)", "%1 %2") end
    return text
end

local LOG_LOOKS = {                     -- sign in front of the number, its color
    c = { "", 1, 1, 1 }, d = { "", 1, 0.82, 0.48 }, l = { "", 0.5, 0.85, 0.55 },
    h = { "+", 0.5, 0.85, 0.55 }, r = { "-", 1, 0.56, 0.48 }, x = { "", 1, 0.3, 0.3 },
}
local FILTERS = {                       -- which lines of the log each of them lets through
    { "Усе" }, { "Скіли", "[cdl]" }, { "Отримав", "[rx]" }, { "Лікування", "[lh]" },
}
local MOMENT_COLORS = { d = { 1, 0.42, 0.37 }, k = { 0.5, 0.85, 0.55 }, c = { 0.95, 0.72, 0.3 } }

local function DescribeLine(line)
    if line.kind == "x" then return "Гине" end
    local spell = line.spell > 0 and GetSpellInfo(line.spell) or "Удар"
    local healer = line.kind == "h" and show.players[line.other]
    return healer and healer.name .. ": " .. spell or spell
end

local function DescribeMoment(moment)
    if moment.kind == "d" then
        local player = show.players[moment.value]
        return (player and player.name or "?") .. " гине"
    elseif moment.kind == "k" then
        return "Боса вбито"
    end
    return GetSpellInfo(moment.value) or "?"
end

local function ShowsLog()
    return show.players[show.selected] and show.tab == "log"
end

-- What the panel lists right now.
local function CurrentLines()
    if not ShowsLog() then return show.moments end
    local wanted = FILTERS[show.filter][2]
    if not wanted then return show.log end
    local lines = {}
    for _, line in ipairs(show.log) do
        if string.find(line.kind, wanted) then lines[#lines + 1] = line end
    end
    return lines
end

local function RefreshCast()
    if not fightPanel then return end
    local player = ShowsLog() and show.players[show.selected]
    local cast = player and player.cast
    if cast then
        fightPanel.cast:SetValue(CastProgress(cast))
        fightPanel.cast.text:SetText(string.format("%s  %.1f", GetSpellInfo(cast.spell) or "",
            math.max(cast.ends - show.position, 0) / 1000))
        fightPanel.cast:Show()
    else
        fightPanel.cast:Hide()
    end
end

local function FillLogRow(row, line)
    local look = LOG_LOOKS[line.kind] or LOG_LOOKS.c
    row.spell = line.spell > 0 and line.spell or nil
    row.icon:SetTexture(line.kind == "x" and "Interface\\Icons\\Ability_Creature_Cursed_02"
        or line.spell > 0 and select(3, GetSpellInfo(line.spell)) or "Interface\\Icons\\INV_Sword_04")
    row.text:SetText(DescribeLine(line))
    row.amount:SetText(line.amount > 0 and look[1] .. FormatNumber(line.amount) or "")
    row.amount:SetTextColor(look[2], look[3], look[4])
end

local function FillEventRow(row, moment)
    row.spell = moment.kind == "c" and moment.value or nil
    row.icon:SetTexture(moment.kind == "c" and select(3, GetSpellInfo(moment.value))
        or moment.kind == "d" and "Interface\\TargetingFrame\\UI-RaidTargetingIcon_8"
        or moment.kind == "k" and "Interface\\TargetingFrame\\UI-RaidTargetingIcon_1"
        or "Interface\\Icons\\INV_Misc_QuestionMark")
    local color = MOMENT_COLORS[moment.kind] or MOMENT_COLORS.c
    row.text:SetText(DescribeMoment(moment))
    row.amount:SetText("")
    row.text:SetTextColor(color[1], color[2], color[3])
end

local function RefreshFight()
    if not fightPanel then return end
    local player, isLog = show.players[show.selected], ShowsLog()

    -- Without a chosen player there is no log, and no tab for it either.
    if player then
        fightPanel.logTab:SetText(player.name)
        fightPanel.logTab:Show()
        fightPanel.eventsTab:SetPoint("TOPLEFT", 156, -10)
    else
        fightPanel.logTab:Hide()
        fightPanel.eventsTab:SetPoint("TOPLEFT", 10, -10)
    end
    if isLog then
        fightPanel.logTab:LockHighlight()
        fightPanel.eventsTab:UnlockHighlight()
    else
        fightPanel.logTab:UnlockHighlight()
        fightPanel.eventsTab:LockHighlight()
    end
    for index, filter in ipairs(fightPanel.filters) do
        if isLog then filter:Show() else filter:Hide() end
        if show.filter == index then
            filter.label:SetTextColor(GOLD[1], GOLD[2], GOLD[3])
        else
            filter.label:SetTextColor(0.7, 0.65, 0.55)
        end
    end

    local lines = CurrentLines()
    show.skip = math.max(0, math.min(show.skip or 0, #lines - FIGHT_ROWS))
    for i = 1, FIGHT_ROWS do
        local row, line = fightPanel.rows[i], lines[show.skip + i]
        row.line = line
        if line then
            row.time:SetText(Clock(line.time))
            row.text:SetTextColor(1, 1, 1)
            if isLog then FillLogRow(row, line) else FillEventRow(row, line) end
            row:Show()
        else
            row:Hide()
        end
    end
    fightPanel.empty:SetText(#lines == 0 and (isLog and "Поки нічого" or "Нічого особливого") or "")
    RefreshCast()
end

local function CreateFight()
    fightPanel = MakePanel("RaidReplayUIFight", 312, 76 + FIGHT_ROWS * ROW_HEIGHT)
    RestorePlace(fightPanel, "RaidReplayUIFight", "TOPRIGHT", UIParent, "TOPRIGHT", -14, -200)
    fightPanel:EnableMouseWheel(true)
    fightPanel:SetScript("OnMouseWheel", function(_, delta)
        show.skip = (show.skip or 0) - delta * 3
        RefreshFight()
    end)

    fightPanel.logTab = MakeButton(fightPanel, 144, "", "Що робив цей гравець", function()
        show.tab, show.skip = "log", 0
        RefreshFight()
    end)
    fightPanel.logTab:SetPoint("TOPLEFT", 10, -10)
    fightPanel.eventsTab = MakeButton(fightPanel, 144, "Події", "Смерті та скіли боса", function()
        show.tab, show.skip = "events", 0
        RefreshFight()
    end)

    fightPanel.filters = {}
    local x = 10
    for index, filter in ipairs(FILTERS) do
        local button = CreateFrame("Button", nil, fightPanel)
        button:SetHeight(20)
        button.label = MakeText(button, "GameFontHighlight", "CENTER")
        button.label:SetPoint("CENTER")
        button.label:SetText(filter[1])
        button:SetWidth(button.label:GetStringWidth() + 14)
        button:SetPoint("TOPLEFT", x, -37)
        button:SetScript("OnClick", function()
            show.filter, show.skip = index, 0
            RefreshFight()
        end)
        x = x + button:GetWidth()
        fightPanel.filters[index] = button
    end

    fightPanel.cast = CreateFrame("StatusBar", nil, fightPanel)
    fightPanel.cast:SetPoint("BOTTOMLEFT", fightPanel, "TOPLEFT", 4, 2)
    fightPanel.cast:SetPoint("BOTTOMRIGHT", fightPanel, "TOPRIGHT", -4, 2)
    fightPanel.cast:SetHeight(16)
    fightPanel.cast:SetStatusBarTexture("Interface\\TargetingFrame\\UI-StatusBar")
    fightPanel.cast:SetStatusBarColor(1, 0.7, 0)
    fightPanel.cast:SetMinMaxValues(0, 1)
    fightPanel.cast.text = MakeText(fightPanel.cast, "GameFontHighlightSmall", "CENTER")
    fightPanel.cast.text:SetPoint("CENTER")

    fightPanel.empty = MakeText(fightPanel, "GameFontDisable", "CENTER")
    fightPanel.empty:SetPoint("CENTER")

    fightPanel.rows = {}
    for i = 1, FIGHT_ROWS do
        local row = CreateFrame("Button", nil, fightPanel)
        row:SetHeight(ROW_HEIGHT)
        row:SetPoint("TOPLEFT", 8, -62 - (i - 1) * ROW_HEIGHT)
        row:SetPoint("TOPRIGHT", -8, -62 - (i - 1) * ROW_HEIGHT)
        row:SetHighlightTexture("Interface\\QuestFrame\\UI-QuestTitleHighlight", "ADD")
        local line = row:CreateTexture(nil, "BACKGROUND")
        line:SetTexture(0.3, 0.23, 0.13, 0.7)
        line:SetPoint("BOTTOMLEFT")
        line:SetPoint("BOTTOMRIGHT")
        line:SetHeight(1)
        row.time = MakeText(row, "GameFontHighlightSmall")
        row.time:SetPoint("LEFT", 4, 0)
        row.time:SetTextColor(0.79, 0.7, 0.55)
        row.icon = MakeIcon(row, 22)
        row.icon:SetPoint("LEFT", 40, 0)
        row.icon:Show()
        row.amount = MakeText(row, "GameFontHighlight", "RIGHT")
        row.amount:SetPoint("RIGHT", -4, 0)
        row.text = MakeText(row, "GameFontHighlight")
        row.text:SetPoint("LEFT", 70, 0)
        row.text:SetPoint("RIGHT", row.amount, "LEFT", -6, 0)
        row.text:SetHeight(14)
        row:SetScript("OnClick", function(self)
            -- A little earlier, to see what led to it. Whoever only watches cannot jump.
            if show.leads and self.line then Seek(self.line.time - (self.line.kind == "c" and 1000 or 5000)) end
        end)
        row:SetScript("OnEnter", function(self)
            GameTooltip:SetOwner(self, "ANCHOR_LEFT")
            if self.spell then
                GameTooltip:SetHyperlink("spell:" .. self.spell)
            else
                GameTooltip:SetText(self.text:GetText())
            end
            if show.leads then GameTooltip:AddLine("Клік: перейти до цього моменту", 0.5, 0.85, 0.55) end
            GameTooltip:Show()
        end)
        row:SetScript("OnLeave", function() GameTooltip:Hide() end)
        fightPanel.rows[i] = row
    end
end

local function RefreshCasts()
    for index, player in pairs(show.players) do
        -- Give a late "done" message a moment before dropping a finished bar.
        if player.cast and show.position > player.cast.ends + 500 then player.cast = nil end
        local row = panel and panel.rows[index]
        if row and player.cast then
            row.cast:SetValue(CastProgress(player.cast))
            row.cast:Show()
        elseif row then
            row.cast:Hide()
        end
    end
    RefreshCast()
end

---------------------------------------------------------------------------------------------------
-- Bar at the top

local function RefreshBar()
    if not bar then return end
    SetShown(bar.playIcon, show.paused)
    SetShown(bar.pauseIcon, not show.paused)
    if not dragging then
        bar.slider:SetValue(show.position)
        bar.time:SetText(Clock(show.position) .. " / " .. Clock(show.duration))
    end
end

local function NextSpeed()
    for _, speed in ipairs(SPEEDS) do
        if speed > show.rate + 0.01 then return speed end
    end
    return SPEEDS[1]
end

-- Only one of the small windows below the bar is open at a time.
local function ToggleBelow(wanted, button)
    for _, frame in ipairs({ marksPanel, picker }) do
        if frame ~= wanted then frame:Hide() end
    end
    if wanted:IsShown() then
        wanted:Hide()
        return false
    end
    wanted:ClearAllPoints()
    wanted:SetPoint("TOP", button, "BOTTOM", 0, -14)
    wanted:Show()
    return true
end

local function CreateBar()
    bar = MakePanel("RaidReplayUIBar", 660, 98)
    RestorePlace(bar, "RaidReplayUIBar", "TOP", UIParent, "TOP", 0, -10)

    bar.title = MakeText(bar, "GameFontNormalLarge")
    bar.title:SetPoint("TOPLEFT", 16, -13)
    bar.time = MakeText(bar, "GameFontHighlight", "CENTER")
    bar.time:SetPoint("TOP", 0, -15)
    bar.close = MakeButton(bar, 80, "Закрити", "Закрити реплей і повернутися назад",
        function() Command("replay stop") end)
    bar.close:SetPoint("TOPRIGHT", -12, -10)

    bar.back = MakeButton(bar, 52, "-10 с", "Назад на 10 секунд", function() Seek(Skip(-SKIP_SECONDS * 1000)) end)
    bar.play = MakeButton(bar, 52, "", "Пауза або продовжити", function()
        if show.paused and show.position >= show.duration then Seek(0) else Command("replay pause") end
    end)
    bar.playIcon = DrawTriangle(bar.play, -4, 1)
    bar.pauseIcon = { DrawBar(bar.play, -5, 4, 12), DrawBar(bar.play, 1, 4, 12) }
    bar.forward = MakeButton(bar, 52, "+10 с", "Вперед на 10 секунд", function() Seek(Skip(SKIP_SECONDS * 1000)) end)
    bar.speed = MakeButton(bar, 48, "1x", "Швидкість: 0.5x, 1x, 2x, 4x",
        function() Command("replay speed " .. NextSpeed()) end)
    bar.walk = MakeButton(bar, 72, "Ходити", "Літати чи ходити по землі", function() Command("replay walk") end)
    bar.camera = MakeButton(bar, 100, "Камера", "Стежити за вибраним гравцем або відпустити камеру", function()
        local player = show.players[show.selected]
        if show.followed > 0 then
            Command("replay follow")
        elseif player then
            Command("replay follow " .. player.name)
        end
    end)
    bar.share = MakeButton(bar, 92, "Запросити", "Вибрати, кого покликати дивитися разом",
        function(self) RaidReplayUI_ToggleInvite(self) end)
    bar.marks = MakeButton(bar, 62, "Мітки", "Поставити мітку на підлогу. Її побачать усі глядачі",
        function(self) ToggleBelow(marksPanel, self) end)
    bar.list = MakeButton(bar, 70, "Записи", "Список записів", function() RaidReplayUI_ToggleList() end)

    local previous
    for _, button in ipairs({ bar.back, bar.play, bar.forward, bar.speed, bar.walk, bar.camera, bar.share, bar.marks,
        bar.list }) do
        if previous then
            button:SetPoint("LEFT", previous, "RIGHT", 4, 0)
        else
            button:SetPoint("BOTTOMLEFT", 14, 11)
        end
        previous = button
    end

    local slider = CreateFrame("Slider", "RaidReplayUISlider", bar, "OptionsSliderTemplate")
    slider:SetPoint("TOPLEFT", 14, -39)
    slider:SetPoint("TOPRIGHT", -14, -39)
    slider:SetHeight(16)
    slider:SetMinMaxValues(0, 1)
    slider:SetValueStep(1000)
    slider:SetValue(0)
    RaidReplayUISliderLow:SetText("")
    RaidReplayUISliderHigh:SetText("")
    RaidReplayUISliderText:SetText("")
    slider:SetScript("OnMouseDown", function() dragging = true end)
    slider:SetScript("OnMouseUp", function(self)
        dragging = false
        Seek(self:GetValue())
    end)
    slider:SetScript("OnValueChanged", function(_, value)
        if dragging then bar.time:SetText(Clock(value) .. " / " .. Clock(show.duration)) end
    end)
    bar.slider = slider

    -- The server reports the time twice a second. In between, move the slider ourselves.
    local sinceCasts = 0
    bar:SetScript("OnUpdate", function(_, elapsed)
        if show.paused then return end
        show.position = math.min(show.position + elapsed * 1000 * show.rate, show.duration)
        RefreshBar()
        sinceCasts = sinceCasts + elapsed
        if sinceCasts > 0.05 then
            sinceCasts = 0
            RefreshCasts()
        end
    end)
end

---------------------------------------------------------------------------------------------------
-- Watching together

local INVITE_ROWS = 10
local RefreshPicker
local invited, invitePage = {}, 1       -- invited: name = when

-- Those who were in the fight. Others can be asked by name, if the raid leader does it. Whoever is known to be online comes first.
local function Candidates()
    local names, known, fighters = {}, { [UnitName("player")] = true }, {}
    for _, player in pairs(show.players) do fighters[player.name] = true end
    local function add(name, online, from)
        if name and online and fighters[name] and not known[name] and not (show.viewers and show.viewers[name]) then
            known[name] = true
            names[#names + 1] = { name = name, from = from }
        end
    end

    for i = 1, GetNumRaidMembers() do
        local name, _, _, _, _, _, _, online = GetRaidRosterInfo(i)
        add(name, online, "рейд")
    end
    for i = 1, GetNumPartyMembers() do add(UnitName("party" .. i), UnitIsConnected("party" .. i), "група") end
    if IsInGuild() then
        for i = 1, GetNumGuildMembers() do
            local name, _, _, _, _, _, _, _, online = GetGuildRosterInfo(i)
            add(name, online, "гільдія")
        end
    end
    for i = 1, GetNumFriends() do
        local name, _, _, _, online = GetFriendInfo(i)
        add(name, online, "друзі")
    end
    for _, player in ipairs(show.players) do add(player.name, true, "був у бою") end
    return names
end

function RefreshPicker()
    local names = Candidates()
    local pages = math.max(1, math.ceil(#names / INVITE_ROWS))
    invitePage = math.max(1, math.min(invitePage, pages))
    for i = 1, INVITE_ROWS do
        local row, candidate = picker.rows[i], names[(invitePage - 1) * INVITE_ROWS + i]
        row.name = candidate and candidate.name
        if candidate then
            local waiting = invited[candidate.name] and GetTime() - invited[candidate.name] < 45
            row.left:SetText(candidate.name)
            row.right:SetText(waiting and "|cff40ff40запрошено|r" or candidate.from)
            row:Show()
        else
            row:Hide()
        end
    end
    picker.page:SetText(invitePage .. " / " .. pages)
    picker.empty:SetText(#names == 0 and "Більше нікого з цього бою запросити.\nІнших можна вписати внизу." or "")
end

local function InviteByName(name)
    name = strtrim(name or "")
    if name == "" then return end
    invited[name] = GetTime()
    Command("replay invite " .. name)
    RefreshPicker()
end

local function CreatePicker()
    picker = MakePanel("RaidReplayUIPicker", 260, 100 + INVITE_ROWS * 20)
    picker:SetFrameStrata("DIALOG")
    tinsert(UISpecialFrames, "RaidReplayUIPicker")      -- closes with Escape

    local title = MakeText(picker, "GameFontNormal")
    title:SetPoint("TOPLEFT", 12, -10)
    title:SetText("Кого запросити?")
    local close = CreateFrame("Button", nil, picker, "UIPanelCloseButton")
    close:SetPoint("TOPRIGHT", 0, 0)
    close:SetScript("OnClick", function() picker:Hide() end)
    picker.empty = MakeText(picker, "GameFontDisable", "CENTER")
    picker.empty:SetPoint("CENTER")

    picker.rows = {}
    for i = 1, INVITE_ROWS do
        local row = CreateFrame("Button", nil, picker)
        row:SetHeight(20)
        row:SetPoint("TOPLEFT", 10, -30 - (i - 1) * 20)
        row:SetPoint("TOPRIGHT", -10, -30 - (i - 1) * 20)
        row:SetHighlightTexture("Interface\\QuestFrame\\UI-QuestTitleHighlight", "ADD")
        row.left = MakeText(row, "GameFontHighlight")
        row.left:SetPoint("LEFT", 4, 0)
        row.right = MakeText(row, "GameFontDisableSmall", "RIGHT")
        row.right:SetPoint("RIGHT", -4, 0)
        row:SetScript("OnClick", function(self) InviteByName(self.name) end)
        picker.rows[i] = row
    end

    local previous = MakeButton(picker, 26, "<", "Попередня сторінка",
        function() invitePage = invitePage - 1; RefreshPicker() end)
    previous:SetPoint("BOTTOMLEFT", 10, 38)
    picker.page = MakeText(picker, "GameFontHighlightSmall", "CENTER")
    picker.page:SetPoint("LEFT", previous, "RIGHT", 6, 0)
    picker.page:SetWidth(50)
    local following = MakeButton(picker, 26, ">", "Наступна сторінка",
        function() invitePage = invitePage + 1; RefreshPicker() end)
    following:SetPoint("LEFT", picker.page, "RIGHT", 6, 0)

    local box = CreateFrame("EditBox", "RaidReplayUIPickerName", picker, "InputBoxTemplate")
    box:SetWidth(140)
    box:SetHeight(20)
    box:SetPoint("BOTTOMLEFT", 18, 12)
    box:SetAutoFocus(false)
    box:SetMaxLetters(24)
    local function send()
        InviteByName(box:GetText())
        box:SetText("")
        box:ClearFocus()
    end
    box:SetScript("OnEnterPressed", send)
    box:SetScript("OnEscapePressed", function(self) self:ClearFocus() end)
    picker.send = MakeButton(picker, 76, "Покликати", "Запросити гравця з цим іменем", send)
    picker.send:SetPoint("BOTTOMRIGHT", -10, 10)
    picker.box = box
    picker:Hide()
end

function RaidReplayUI_ToggleInvite(button)
    if not ToggleBelow(picker, button) then return end
    invitePage = 1
    if IsInGuild() then GuildRoster() end               -- the answer comes later, see GUILD_ROSTER_UPDATE
    ShowFriends()
    RefreshPicker()
end

local AIM_SPELL = 53349                                 -- the same as in the server module
local MARK_COLORS = {
    { 0.9, 0.1, 0.1, "Червона" }, { 0.2, 0.4, 1, "Синя" }, { 0.1, 0.8, 0.2, "Зелена" }, { 1, 0.85, 0.1, "Жовта" },
    { 0.65, 0.2, 0.9, "Фіолетова" },
}

-- The spell comes and goes with every replay, there is no need to read about it.
local function IsAboutAiming(_, _, message)
    local name = GetSpellInfo(AIM_SPELL)
    return name and (message == string.format(ERR_LEARN_SPELL_S, name)
        or message == string.format(ERR_SPELL_UNLEARNED_S, name)) or false
end
ChatFrame_AddMessageEventFilter("CHAT_MSG_SYSTEM", IsAboutAiming)

local function CreateParty()
    CreatePicker()

    marksPanel = MakePanel("RaidReplayUIMarks", 280, 38)
    marksPanel:SetFrameStrata("DIALOG")
    marksPanel.marks = {}
    for color, look in ipairs(MARK_COLORS) do
        -- Only the client itself can turn the cursor into a circle on the ground, and only for a spell.
        -- The server has given us a harmless one and takes the place of the click instead of casting it.
        local mark = CreateFrame("Button", "RaidReplayUIMark" .. color, marksPanel, "SecureActionButtonTemplate")
        mark:SetWidth(20)
        mark:SetHeight(20)
        mark:SetPoint("LEFT", 10 + (color - 1) * 26, 0)
        mark:RegisterForClicks("LeftButtonUp", "RightButtonUp")
        mark:SetAttribute("type1", "spell")
        mark:SetAttribute("spell1", (GetSpellInfo(AIM_SPELL)))
        local edge = mark:CreateTexture(nil, "BACKGROUND")
        edge:SetTexture(0, 0, 0, 1)
        edge:SetAllPoints()
        local fill = mark:CreateTexture(nil, "ARTWORK")
        fill:SetTexture(look[1], look[2], look[3], 1)
        fill:SetPoint("TOPLEFT", 2, -2)
        fill:SetPoint("BOTTOMRIGHT", -2, 2)
        mark:SetHighlightTexture("Interface\\Buttons\\ButtonHilight-Square", "ADD")
        mark:SetScript("PreClick", function(_, click)
            Command(click == "RightButton" and "replay mark clear " .. color or "replay mark aim " .. color)
        end)
        mark:SetScript("OnEnter", function(self)
            GameTooltip:SetOwner(self, "ANCHOR_BOTTOM")
            GameTooltip:SetText(look[4] .. " мітка")
            GameTooltip:AddLine("Лівий клік: вибрати місце на підлозі", 1, 1, 1)
            GameTooltip:AddLine("Правий клік: прибрати", 1, 1, 1)
            GameTooltip:Show()
        end)
        mark:SetScript("OnLeave", function() GameTooltip:Hide() end)
        marksPanel.marks[color] = mark
    end
    local clear = MakeButton(marksPanel, 126, "Прибрати мітки", "Прибрати всі мітки одразу",
        function() Command("replay mark clear") end)
    clear:SetPoint("RIGHT", -8, 0)
    marksPanel.clear = clear

    viewersPanel = MakePanel("RaidReplayUIViewers", 160, 60)
    RestorePlace(viewersPanel, "RaidReplayUIViewers", "TOPLEFT", UIParent, "TOPLEFT", 246, -140)
    viewersPanel.title = MakeText(viewersPanel, "GameFontNormal")
    viewersPanel.title:SetPoint("TOPLEFT", 10, -9)
    viewersPanel.rows = {}
    viewersPanel:Hide()
end

local function ViewerRow(index)
    local row = viewersPanel.rows[index]
    if row then return row end

    row = CreateFrame("Button", nil, viewersPanel)
    row:SetHeight(18)
    row:SetPoint("TOPLEFT", 8, -26 - (index - 1) * 18)
    row:SetPoint("TOPRIGHT", -8, -26 - (index - 1) * 18)
    row:SetHighlightTexture("Interface\\QuestFrame\\UI-QuestTitleHighlight", "ADD")
    row.text = MakeText(row, "GameFontHighlightSmall")
    row.text:SetPoint("LEFT", 4, 0)
    row:SetScript("OnClick", function(self)
        if show.leads and index > 1 then Command("replay lead " .. self.name) end
    end)
    row:SetScript("OnEnter", function(self)
        if not show.leads or index == 1 then return end
        GameTooltip:SetOwner(self, "ANCHOR_LEFT")
        GameTooltip:SetText("Передати керування")
        GameTooltip:Show()
    end)
    row:SetScript("OnLeave", function() GameTooltip:Hide() end)
    viewersPanel.rows[index] = row
    return row
end

StaticPopupDialogs.RAIDREPLAYUI_INVITE = {
    text = "%s запрошує подивитися реплей:\n%s",
    button1 = ACCEPT,
    button2 = DECLINE,
    OnAccept = function() Command("replay join") end,
    OnCancel = function(_, _, reason)
        if reason == "clicked" then Command("replay decline") end
    end,
    timeout = 60,
    whileDead = 1,
    hideOnEscape = 1,
}

---------------------------------------------------------------------------------------------------
-- Players on the left

local function RefreshPlayer(index)
    local row, player = panel and panel.rows[index], show.players[index]
    if not row or not player then return end

    local color = RAID_CLASS_COLORS[CLASSES[player.class] or ""] or { r = 0.8, g = 0.8, b = 0.8 }
    row.name:SetText(player.name)
    row.name:SetTextColor(color.r, color.g, color.b)
    row.health:SetValue(math.max(player.health, 0))
    if player.health < 0 then
        row.state:SetText("немає")
    elseif player.health == 0 then
        row.state:SetText("|cffff6b5eмертвий|r")
    else
        row.state:SetText(player.health .. "%")
    end
    row:SetAlpha(player.health > 0 and 1 or 0.65)
    SetShown(row.edges, show.selected == index)
end

local function CreateRow(index)
    local row = CreateFrame("Button", nil, panel)
    row.health = CreateFrame("StatusBar", nil, row)
    row.health:SetPoint("TOPLEFT", 0, -1)
    row.health:SetPoint("BOTTOMRIGHT", 0, 1)
    row.health:SetStatusBarTexture("Interface\\TargetingFrame\\UI-StatusBar")
    row.health:SetStatusBarColor(0.12, 0.36, 0.16)
    row.health:SetMinMaxValues(0, 100)
    local back = row.health:CreateTexture(nil, "BACKGROUND")
    back:SetAllPoints()
    back:SetTexture(0.04, 0.03, 0.02, 1)

    row.edges = {}
    for i, side in ipairs({ { "TOPLEFT", "TOPRIGHT" }, { "BOTTOMLEFT", "BOTTOMRIGHT" }, { "TOPLEFT", "BOTTOMLEFT" },
        { "TOPRIGHT", "BOTTOMRIGHT" } }) do
        local edge = row.health:CreateTexture(nil, "OVERLAY")
        edge:SetTexture(GOLD[1], GOLD[2], GOLD[3], 1)
        edge:SetPoint(side[1])
        edge:SetPoint(side[2])
        if i <= 2 then edge:SetHeight(1) else edge:SetWidth(1) end
        edge:Hide()
        row.edges[i] = edge
    end

    row.cast = CreateFrame("StatusBar", nil, row.health)
    row.cast:SetPoint("BOTTOMLEFT")
    row.cast:SetPoint("BOTTOMRIGHT")
    row.cast:SetHeight(3)
    row.cast:SetStatusBarTexture("Interface\\TargetingFrame\\UI-StatusBar")
    row.cast:SetStatusBarColor(1, 0.7, 0)
    row.cast:SetMinMaxValues(0, 1)
    row.cast:Hide()

    row.name = MakeText(row.health, "GameFontNormal")
    row.name:SetPoint("LEFT", 8, 0)
    row.name:SetPoint("RIGHT", -58, 0)
    row.name:SetHeight(13)
    row.state = MakeText(row.health, "GameFontHighlightSmall", "RIGHT")
    row.state:SetPoint("RIGHT", -6, 0)

    -- The health bar covers the button, so its own highlight would stay hidden behind it.
    local hover = row.health:CreateTexture(nil, "OVERLAY")
    hover:SetAllPoints()
    hover:SetTexture(1, 1, 1, 0.12)
    hover:Hide()
    row:SetScript("OnEnter", function(self)
        hover:Show()
        GameTooltip:SetOwner(self, "ANCHOR_RIGHT")
        GameTooltip:SetText(show.selected == index and "Клік: прибрати лог і відпустити камеру" or "Клік: лог і камера")
        GameTooltip:Show()
    end)
    row:SetScript("OnLeave", function()
        hover:Hide()
        GameTooltip:Hide()
    end)
    row:SetScript("OnClick", function()
        local player = show.players[index]
        if not player then return end
        if show.selected == index then
            if show.followed > 0 then Command("replay follow") end
            Command("replay log")
        else
            show.tab = "log"
            Command("replay follow " .. player.name)
        end
    end)
    return row
end

local function CreatePanel()
    panel = MakePanel("RaidReplayUIPlayers", 220, 100)
    RestorePlace(panel, "RaidReplayUIPlayers", "TOPLEFT", UIParent, "TOPLEFT", 14, -140)
    panel.title = MakeText(panel, "GameFontNormal", "CENTER")
    panel.title:SetPoint("TOP", 0, -10)
    panel.rows = {}
end

local function LayoutPlayers()
    local count = #show.players
    -- Everyone has to fit between the portrait of the player and the chat, so big raids get a second column.
    local columns = count > 25 and 2 or 1
    local lines = math.max(math.ceil(count / columns), 1)
    local width = columns > 1 and 160 or 200
    local room = UIParent:GetHeight() - 140 - 40 - 100
    local height = math.max(MIN_PLAYER_HEIGHT, math.min(MAX_PLAYER_HEIGHT, room / lines))
    for index = 1, count do
        panel.rows[index] = panel.rows[index] or CreateRow(index)
        local row = panel.rows[index]
        local column, line = math.floor((index - 1) / lines), (index - 1) % lines
        row:SetWidth(width)
        row:SetHeight(height)
        row:ClearAllPoints()
        row:SetPoint("TOPLEFT", 10 + column * (width + 4), -30 - line * height)
        row:Show()
        RefreshPlayer(index)
    end
    for index = count + 1, #panel.rows do panel.rows[index]:Hide() end
    panel.title:SetText("Гравці: " .. count)
    panel:SetWidth(20 + columns * (width + 4) - 4)
    panel:SetHeight(40 + lines * height)
end

---------------------------------------------------------------------------------------------------
-- List of recordings

local function RefreshList()
    if not list then return end
    local pages = math.max(1, math.ceil(#recordings / ROWS_PER_PAGE))
    page = math.max(1, math.min(page, pages))

    for i = 1, ROWS_PER_PAGE do
        local row, recording = list.rows[i], recordings[(page - 1) * ROWS_PER_PAGE + i]
        row.recording = recording
        if recording then
            row.left:SetText(recording.id .. ". " .. recording.boss)
            SetShown({ row.give }, recording.mayGive)
            SetShown({ row.erase }, recording.mayDelete)
            row.right:SetText(string.format("%s, %s, гравців: %d", RESULTS[recording.result] or "?",
                Clock(recording.duration), recording.players))
            row:Show()
        else
            row:Hide()
        end
    end

    list.page:SetText(page .. " / " .. pages)
    list.empty:SetText(#recordings == 0 and list.hint or "")
end

---------------------------------------------------------------------------------------------------
-- Who has been given access to a fight

local ACCESS_ROWS = 8
local guests, accessPage = {}, 1

local function RefreshAccess()
    local pages = math.max(1, math.ceil(#guests / ACCESS_ROWS))
    accessPage = math.max(1, math.min(accessPage, pages))
    for i = 1, ACCESS_ROWS do
        local row, name = access.rows[i], guests[(accessPage - 1) * ACCESS_ROWS + i]
        row.name = name
        if name then
            row.text:SetText(name)
            row:Show()
        else
            row:Hide()
        end
    end
    access.page:SetText(accessPage .. " / " .. pages)
    SetShown({ access.previous, access.following, access.page }, pages > 1)
    access.empty:SetText(#guests == 0 and "Поки що ніхто.\nУчасники бою бачать його й так." or "")
end

local function CreateAccess()
    access = MakePanel("RaidReplayUIAccess", 280, 154 + ACCESS_ROWS * 20)
    access:SetPoint("CENTER")
    access:SetFrameStrata("FULLSCREEN_DIALOG")          -- above the list it is opened from
    tinsert(UISpecialFrames, "RaidReplayUIAccess")      -- closes with Escape

    local title = MakeText(access, "GameFontNormal")
    title:SetPoint("TOPLEFT", 12, -10)
    title:SetText("Кому ще відкрито бій")
    access.boss = MakeText(access, "GameFontHighlightSmall")
    access.boss:SetPoint("TOPLEFT", 12, -28)
    access.boss:SetWidth(250)
    access.boss:SetHeight(12)
    local close = CreateFrame("Button", nil, access, "UIPanelCloseButton")
    close:SetPoint("TOPRIGHT", 0, 0)
    close:SetScript("OnClick", function() access:Hide() end)
    access.empty = MakeText(access, "GameFontDisable", "CENTER")
    access.empty:SetPoint("CENTER")

    access.rows = {}
    for i = 1, ACCESS_ROWS do
        local row = CreateFrame("Frame", nil, access)
        row:SetHeight(20)
        row:SetPoint("TOPLEFT", 10, -46 - (i - 1) * 20)
        row:SetPoint("TOPRIGHT", -10, -46 - (i - 1) * 20)
        row.text = MakeText(row, "GameFontHighlight")
        row.text:SetPoint("LEFT", 4, 0)
        row.take = MakeButton(row, 70, "Забрати", "Цей гравець більше не бачитиме бою",
            function() Command("replay take " .. access.id .. " " .. row.name) end)
        row.take:SetHeight(18)
        row.take:SetPoint("RIGHT", 0, 0)
        access.rows[i] = row
    end

    access.previous = MakeButton(access, 26, "<", "Попередня сторінка",
        function() accessPage = accessPage - 1; RefreshAccess() end)
    access.previous:SetPoint("BOTTOMLEFT", 10, 74)
    access.page = MakeText(access, "GameFontHighlightSmall", "CENTER")
    access.page:SetPoint("LEFT", access.previous, "RIGHT", 6, 0)
    access.page:SetWidth(50)
    access.following = MakeButton(access, 26, ">", "Наступна сторінка",
        function() accessPage = accessPage + 1; RefreshAccess() end)
    access.following:SetPoint("LEFT", access.page, "RIGHT", 6, 0)

    local box = CreateFrame("EditBox", "RaidReplayUIAccessName", access, "InputBoxTemplate")
    box:SetWidth(140)
    box:SetHeight(20)
    box:SetPoint("BOTTOMLEFT", 18, 12)
    box:SetAutoFocus(false)
    box:SetMaxLetters(24)
    local function add()
        local name = strtrim(box:GetText())
        if name ~= "" then Command("replay give " .. access.id .. " " .. name) end
        box:SetText("")
        box:ClearFocus()
    end
    box:SetScript("OnEnterPressed", add)
    box:SetScript("OnEscapePressed", function(self) self:ClearFocus() end)
    access.add = MakeButton(access, 76, "Додати", "Відкрити бій цьому персонажу. Він може бути не в грі", add)
    access.add:SetPoint("BOTTOMRIGHT", -10, 10)
    access.box = box

    -- What the server has answered, right where the player is looking.
    access.note = MakeText(access, "GameFontNormalSmall")
    access.note:SetPoint("BOTTOMLEFT", 12, 38)
    access.note:SetWidth(256)
    access.note:SetHeight(32)
    access:Hide()
end

local function ShowAccess(recording)
    if not access then CreateAccess() end
    if access:IsShown() and access.id == recording.id then
        access:Hide()
        return
    end
    access.id = recording.id
    access.boss:SetText(recording.id .. ". " .. recording.boss)
    access.note:SetText("")
    guests, accessPage = {}, 1
    RefreshAccess()
    access:Show()
    Command("replay access " .. recording.id)
end

StaticPopupDialogs.RAIDREPLAYUI_DELETE = {
    text = "%s\n%s",
    button1 = YES,
    button2 = NO,
    OnAccept = function()
        Command("replay delete " .. StaticPopupDialogs.RAIDREPLAYUI_DELETE.id)
        Command("replay ui")
    end,
    timeout = 0,
    whileDead = 1,
    hideOnEscape = 1,
}

local function CreateList()
    list = MakePanel("RaidReplayUIList", 520, 86 + ROWS_PER_PAGE * 20)
    list:SetPoint("CENTER")
    list:SetFrameStrata("DIALOG")
    tinsert(UISpecialFrames, "RaidReplayUIList")        -- closes with Escape

    local title = MakeText(list, "GameFontNormalLarge")
    title:SetPoint("TOPLEFT", 14, -12)
    title:SetText("Реплеї рейдів")
    local close = CreateFrame("Button", nil, list, "UIPanelCloseButton")
    close:SetPoint("TOPRIGHT", 0, 0)
    close:SetScript("OnClick", function() list:Hide() end)

    list.empty = MakeText(list, "GameFontDisable", "CENTER")
    list.empty:SetPoint("CENTER")
    list.hint = "Записів твоїх боїв ще немає."

    list.rows = {}
    for i = 1, ROWS_PER_PAGE do
        local row = CreateFrame("Button", nil, list)
        row:SetHeight(20)
        row:SetPoint("TOPLEFT", 12, -38 - (i - 1) * 20)
        row:SetPoint("TOPRIGHT", -12, -38 - (i - 1) * 20)
        row:SetHighlightTexture("Interface\\QuestFrame\\UI-QuestTitleHighlight", "ADD")
        row.left = MakeText(row, "GameFontHighlight")
        row.left:SetPoint("LEFT", 4, 0)
        row.right = MakeText(row, "GameFontHighlightSmall", "RIGHT")
        row.right:SetPoint("RIGHT", -46, 0)

        row.give = CreateFrame("Button", nil, row)
        row.give:SetWidth(18)
        row.give:SetHeight(18)
        row.give:SetPoint("RIGHT", -22, 0)
        local plus = row.give:CreateTexture(nil, "ARTWORK")
        plus:SetAllPoints()
        plus:SetTexture("Interface\\Buttons\\UI-PlusButton-Up")
        row.give:SetScript("OnClick", function() ShowAccess(row.recording) end)
        row.give:SetScript("OnEnter", function(self)
            GameTooltip:SetOwner(self, "ANCHOR_RIGHT")
            GameTooltip:SetText("Кому відкрито цей бій: додати або забрати")
            GameTooltip:Show()
        end)
        row.give:SetScript("OnLeave", function() GameTooltip:Hide() end)

        row.erase = CreateFrame("Button", nil, row, "UIPanelCloseButton")
        row.erase:SetWidth(22)
        row.erase:SetHeight(22)
        row.erase:SetPoint("RIGHT", 2, 0)
        row.erase:SetScript("OnClick", function()
            StaticPopupDialogs.RAIDREPLAYUI_DELETE.id = row.recording.id
            StaticPopup_Show("RAIDREPLAYUI_DELETE", row.recording.forEveryone and "Видалити реплей назавжди в усіх?"
                or "Видалити реплей зі свого списку?\nІнші бачитимуть його далі.", row.recording.id .. ". " .. row.recording.boss)
        end)
        row:SetScript("OnClick", function(self)
            if self.recording then
                Command("replay play " .. self.recording.id)
                list:Hide()
            end
        end)
        list.rows[i] = row
    end

    local previous = MakeButton(list, 30, "<", "Новіші", function() page = page - 1; RefreshList() end)
    previous:SetPoint("BOTTOMLEFT", 12, 12)
    list.page = MakeText(list, "GameFontHighlight", "CENTER")
    list.page:SetPoint("LEFT", previous, "RIGHT", 8, 0)
    list.page:SetWidth(60)
    local following = MakeButton(list, 30, ">", "Старіші", function() page = page + 1; RefreshList() end)
    following:SetPoint("LEFT", list.page, "RIGHT", 8, 0)

    local record = MakeButton(list, 170, "Почати / зупинити запис", "Ручний запис у рейді чи підземеллі",
        function() Command("replay record") end)
    record:SetPoint("BOTTOMRIGHT", -12, 12)
end

function RaidReplayUI_ToggleList()
    if not list then CreateList() end
    if list:IsShown() then
        list:Hide()
        return
    end
    recordings, page = {}, 1
    list.hint = "Завантажую. Якщо довго нічого немає, на сервері немає модуля."
    RefreshList()
    list:Show()
    Command("replay ui")
end

---------------------------------------------------------------------------------------------------
-- Record button. Appears only where the server says that recording is possible.

local function RefreshRecorder()
    if recording.state < 0 or show.active or (recording.state == 0 and not recording.mayPress) then
        if recorder then recorder:Hide() end
        return
    end

    if recording.state > 0 then
        recorder.dot:SetVertexColor(1, 0.1, 0.1)
        recorder.text:SetText((recording.state == 2 and "Бій з босом " or recording.mayPress and "Стоп " or "Запис ")
            .. Clock((GetTime() - recording.startedAt) * 1000))
    else
        recorder.dot:SetVertexColor(0.55, 0.55, 0.55)
        recorder.dot:SetAlpha(1)
        recorder.text:SetText("Записати реплей")
    end
    recorder:Show()
end

local function CreateRecorder()
    recorder = CreateFrame("Button", "RaidReplayUIRecorder", UIParent)
    recorder:SetWidth(150)
    recorder:SetHeight(28)
    RestorePlace(recorder, "RaidReplayUIRecorder", "TOP", UIParent, "TOP", 0, -12)
    recorder:SetFrameStrata("HIGH")
    recorder:SetBackdrop(BACKDROP)
    recorder:SetBackdropColor(GROUND[1], GROUND[2], GROUND[3], GROUND[4])
    recorder:SetBackdropBorderColor(BORDER[1], BORDER[2], BORDER[3])
    recorder:SetMovable(true)
    recorder:SetClampedToScreen(true)
    recorder:RegisterForDrag("LeftButton")
    recorder:SetScript("OnDragStart", recorder.StartMoving)
    recorder:SetScript("OnDragStop", function(self)
        self:StopMovingOrSizing()
        SavePlace(self, "RaidReplayUIRecorder")
    end)

    recorder.dot = recorder:CreateTexture(nil, "ARTWORK")
    recorder.dot:SetTexture("Interface\\COMMON\\Indicator-Gray")
    recorder.dot:SetWidth(16)
    recorder.dot:SetHeight(16)
    recorder.dot:SetPoint("LEFT", 8, 0)
    recorder.text = MakeText(recorder, "GameFontHighlightSmall")
    recorder.text:SetPoint("LEFT", 28, 0)

    recorder:SetScript("OnClick", function()
        if recording.mayPress then Command("replay record") end
    end)
    recorder:SetScript("OnEnter", function(self)
        GameTooltip:SetOwner(self, "ANCHOR_BOTTOM")
        if recording.state == 2 then
            GameTooltip:SetText("Бій з босом записується сам і сам зупиниться")
        elseif not recording.mayPress then
            GameTooltip:SetText("Іде запис. Зупинити його може лідер або помічник")
        elseif recording.state == 1 then
            GameTooltip:SetText("Клікни, щоб зупинити й зберегти")
        else
            GameTooltip:SetText("Клікни, щоб почати запис. Кнопку можна перетягнути")
        end
        GameTooltip:Show()
    end)
    recorder:SetScript("OnLeave", function() GameTooltip:Hide() end)

    local since = 0
    recorder:SetScript("OnUpdate", function(_, elapsed)
        if recording.state < 1 then return end
        recorder.dot:SetAlpha(0.6 + 0.4 * math.sin(GetTime() * 5))
        since = since + elapsed
        if since > 0.2 then
            since = 0
            RefreshRecorder()
        end
    end)
end

---------------------------------------------------------------------------------------------------
-- Messages from the server

local handlers = {}

function handlers.B(_, duration, boss)                  -- a replay begins
    -- Without this answer the server would offer its own simple control.
    Command("replay hello")
    if not bar then CreateBar(); CreateParty(); CreatePanel(); CreateFight() end
    show.active, show.position, show.followed, show.selected, show.leads = true, 0, 0, 0, true
    show.duration = math.max(tonumber(duration) or 1, 1)
    show.players, show.moments, show.log = {}, {}, {}
    show.skip, show.filter, show.tab = 0, 1, "events"
    bar.title:SetText(boss)
    bar.slider:SetMinMaxValues(0, show.duration)
    bar:Show()
    handlers.V("1", "")
    panel:Show()
    LayoutPlayers()
    fightPanel:Show()
    RefreshFight()
    RefreshBar()
    RefreshRecorder()
end

function handlers.P(index, class, name)
    if not panel then return end
    show.players[tonumber(index)] = { name = name, class = tonumber(class), health = -1 }
    LayoutPlayers()
end

function handlers.M(moments)                            -- the list of events
    if not show.active then return end
    for time, kind, value in string.gmatch(moments, "(%d+),(%a),(%d+);") do
        tinsert(show.moments, { time = tonumber(time), kind = kind, value = tonumber(value) })
    end
    RefreshFight()
end

function handlers.T(position, paused, rate, followed, walking, selected)
    if not show.active then return end
    bar.walk:SetText(walking == "1" and "Літати" or "Ходити")
    show.position = tonumber(position)
    show.paused = paused == "1"
    show.rate = tonumber(rate) / 100
    bar.speed:SetText(show.rate .. "x")
    show.followed = tonumber(followed)
    local before = show.selected
    show.selected = tonumber(selected) or 0
    if before ~= show.selected then
        RefreshPlayer(before)
        RefreshPlayer(show.selected)
        RefreshFight()
    end
    SetUsable(bar.camera, show.selected > 0 or show.followed > 0)
    bar.camera:SetText(show.followed > 0 and "Відпустити" or "Камера")
    RefreshBar()
end

function handlers.G(index)                              -- the log starts over
    show.log = {}
    if ShowsLog() then show.skip = 0 end
    RefreshFight()
end

function handlers.N(lines)                              -- new lines of the log
    if not show.active then return end
    for time, kind, spell, other, amount in string.gmatch(lines, "(%d+),(%a),(%d+),(%d+),(%d+);") do
        tinsert(show.log, 1, { time = tonumber(time), kind = kind, spell = tonumber(spell), other = tonumber(other),
            amount = tonumber(amount) })
        show.log[LOG_KEEPS + 1] = nil
        -- Whoever has scrolled down keeps looking at the same lines.
        local wanted = FILTERS[show.filter][2]
        if ShowsLog() and show.skip > 0 and (not wanted or string.find(kind, wanted)) then show.skip = show.skip + 1 end
    end
    if ShowsLog() then RefreshFight() end
end

function handlers.H(changes)
    for index, health in string.gmatch(changes, "(%d+),(%-?%d+);") do
        local player = show.players[tonumber(index)]
        if player then
            player.health = tonumber(health)
            RefreshPlayer(tonumber(index))
        end
    end
end

function handlers.C(casts)                              -- casts that take time
    for index, kind, spell, time in string.gmatch(casts, "(%d+),(%l),(%d+),(%d+);") do
        local player = show.players[tonumber(index)]
        spell, time = tonumber(spell), tonumber(time)
        if player then
            local cast = player.cast
            if kind == "s" or kind == "c" then
                player.cast = { spell = spell, channel = kind == "c", begins = show.position,
                    ends = show.position + time * show.rate }
            elseif cast and (kind == "g" and not cast.channel or kind == "f" and cast.spell == spell
                or kind == "e" and cast.channel) then
                player.cast = nil
            end
        end
    end
    RefreshCasts()
end

function handlers.R()                                   -- the time has jumped, old casts no longer apply
    for _, player in pairs(show.players) do player.cast = nil end
    RefreshCasts()
end

function handlers.Q(state, elapsed, mayPress)                     -- state of the record button
    -- From now on this character may ask for the state after /reload. Other servers are never bothered.
    RaidReplayUIDB = RaidReplayUIDB or {}
    RaidReplayUIDB.known = true

    if not recorder then CreateRecorder() end
    recording.state = tonumber(state)
    recording.mayPress = mayPress == "1"
    recording.startedAt = GetTime() - tonumber(elapsed) / 1000
    RefreshRecorder()
end

function handlers.E()
    show.active, dragging = false, false
    if bar and bar:IsShown() then
        for _, frame in ipairs({ bar, panel, fightPanel, marksPanel, picker, viewersPanel }) do frame:Hide() end
    end
    RefreshRecorder()
end

function handlers.V(leads, names)                       -- who watches together, the first one is in control
    if not bar then return end
    show.leads = leads == "1"
    for _, button in ipairs({ bar.back, bar.play, bar.forward, bar.speed, bar.share, bar.marks }) do
        SetUsable(button, show.leads)
    end
    if not show.leads then
        picker:Hide()
        marksPanel:Hide()
    end
    show.viewers = {}
    bar.slider:EnableMouse(show.leads)

    local count = 0
    for name in string.gmatch(names, "[^,]+") do
        count = count + 1
        show.viewers[name] = true
        local row = ViewerRow(count)
        row.name = name
        row.text:SetText(count == 1 and "|cffffd100" .. name .. "|r (веде)" or name)
        row:Show()
    end
    for index = count + 1, #viewersPanel.rows do viewersPanel.rows[index]:Hide() end
    viewersPanel.title:SetText("Глядачі: " .. count)
    viewersPanel:SetHeight(34 + count * 18)
    if count > 1 then viewersPanel:Show() else viewersPanel:Hide() end
    if picker and picker:IsShown() then RefreshPicker() end
end

function handlers.I(host, boss)                         -- an invitation to watch
    Command("replay hello")
    StaticPopup_Show("RAIDREPLAYUI_INVITE", host, boss)
end

function handlers.S() recordings = {} end

function handlers.A(id, first, names)                   -- who has been given access, in several parts if need be
    if not access or access.id ~= tonumber(id) then return end
    if first == "1" then guests = {} end
    for name in string.gmatch(names or "", "[^,]+") do tinsert(guests, name) end
    RefreshAccess()
end


function handlers.L(id, result, duration, players, _, mayGive, mayDelete, boss)
    tinsert(recordings, { id = tonumber(id), result = tonumber(result), duration = tonumber(duration),
        players = tonumber(players), boss = boss, mayGive = mayGive == "1",
        mayDelete = mayDelete ~= "0", forEveryone = mayDelete == "2" })
end

function handlers.F()
    if list then list.hint = "Записів твоїх боїв ще немає." end
    RefreshList()
end

---------------------------------------------------------------------------------------------------
-- Button in the Escape menu

local function AddMenuButton()
    if RaidReplayUIMenuButton then return end
    -- It goes below the last button, so that menus changed by other addons stay as they are.
    local button = CreateFrame("Button", "RaidReplayUIMenuButton", GameMenuFrame, "GameMenuButtonTemplate")
    button:SetPoint("TOP", GameMenuButtonContinue, "BOTTOM", 0, -12)
    button:SetText("Реплеї рейдів")
    button:SetScript("OnClick", function()
        HideUIPanel(GameMenuFrame)
        if not list or not list:IsShown() then RaidReplayUI_ToggleList() end
    end)
    GameMenuFrame:SetHeight(GameMenuFrame:GetHeight() + button:GetHeight() + 12)
end

local askIn
local events = CreateFrame("Frame")
events:SetScript("OnUpdate", function(_, elapsed)
    if not askIn then return end
    askIn = askIn - elapsed
    if askIn <= 0 then
        askIn = nil
        Command("replay button")
    end
end)
events:RegisterEvent("PLAYER_LOGIN")
events:RegisterEvent("CHAT_MSG_ADDON")
events:RegisterEvent("PLAYER_ENTERING_WORLD")
events:RegisterEvent("PARTY_LEADER_CHANGED")
events:RegisterEvent("RAID_ROSTER_UPDATE")
events:RegisterEvent("PARTY_MEMBERS_CHANGED")
events:RegisterEvent("GUILD_ROSTER_UPDATE")
events:RegisterEvent("FRIENDLIST_UPDATE")
events:SetScript("OnEvent", function(_, event, prefix, message)
    if event == "PLAYER_LOGIN" then
        AddMenuButton()
    elseif event == "PLAYER_ENTERING_WORLD" then
        -- Any loading screen ends a replay, and a new one announces itself.
        handlers.E()
        if RaidReplayUIDB and RaidReplayUIDB.known and IsInInstance() then Command("replay button") end
    elseif event == "PARTY_LEADER_CHANGED" or event == "RAID_ROSTER_UPDATE"
        or event == "PARTY_MEMBERS_CHANGED" then
        if picker and picker:IsShown() then RefreshPicker() end
        -- Whether this player may press the button could have changed. Many of these come at once.
        if RaidReplayUIDB and RaidReplayUIDB.known and IsInInstance() then askIn = 1 end
    elseif event == "GUILD_ROSTER_UPDATE" or event == "FRIENDLIST_UPDATE" then
        if picker and picker:IsShown() then RefreshPicker() end
    elseif prefix == PREFIX then
        local kind, rest = string.match(message, "^(%u)~?(.*)$")
        if kind and handlers[kind] then handlers[kind](strsplit("~", rest)) end
    elseif prefix == COMMAND_PREFIX then
        -- "m" + counter + text: what the command would have printed to chat
        local text = string.match(message, "^m%d%d%d%d(.+)$")
        if text and access and access:IsShown() then
            access.note:SetText(text)
        elseif text then
            UIErrorsFrame:AddMessage(text, 1, 0.82, 0)
        end
    end
end)

SLASH_RAIDREPLAYUI1 = "/replay"
SlashCmdList.RAIDREPLAYUI = RaidReplayUI_ToggleList
