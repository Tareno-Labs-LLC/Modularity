// ParlexSocial Cloud Script - the server half of ParlexPlayers and ParlexChat
// (include/ParlexServicesScriptApi.h): find players by display name, and direct
// messages between friends.
//
// Paste this into your game's Cloud Script page on the Parlex dashboard next to the
// ParlexGrant handlers (both files' handlers can live in one revision), upload it as
// a revision, dry-run it as a player, then make it live.
//
// The profile card's Level display reads the "XP" statistic, so enable "XP" on the
// profile card (and write it from your server) if you show a level.
//
// Chat is stored in internal data the player cannot read or write directly:
//   "ParlexChat.<otherId>"  JSON array of {From, Text, Time}, newest 50, on BOTH players
//   "ParlexChatIndex"       JSON object {otherId: {Name, Last, LastTime, Unread}}
//   (the sender's recent send times live in ParlexChatIndex under "__rate")
// Cloud Script runs for 1.5 s at most, so every server call below is kept to a few.

var CHAT_MAX_LENGTH = 200;
var CHAT_KEEP = 50;
var CHAT_MIN_GAP_MS = 1500;
var CHAT_PER_MINUTE = 30;

function trimText(s) { return String(s === undefined || s === null ? "" : s).replace(/^\s+|\s+$/g, ""); }

function readInternal(playerId, key, fallback) {
    try {
        var data = server.GetUserInternalData({ PlayFabId: playerId, Keys: [key] });
        var entry = data && data.Data && data.Data[key];
        if (!entry) return fallback;
        var raw = (typeof entry === "object" && entry.Value !== undefined) ? entry.Value : entry;
        return JSON.parse(raw);
    } catch (e) {
        return fallback;
    }
}

function writeInternal(playerId, key, value) {
    var update = {};
    update[key] = JSON.stringify(value);
    server.UpdateUserInternalData({ PlayFabId: playerId, Data: update });
}

function looksLikeId(s) { return /^[0-9A-Fa-f]{12,20}$/.test(s); }

function displayNameOf(playerId) {
    try {
        var card = server.GetPlayerProfile({ PlayFabId: playerId, ProfileConstraints: { ShowDisplayName: true } });
        var n = card && card.PlayerProfile && card.PlayerProfile.DisplayName;
        if (n) return n;
    } catch (e) { /* fall through */ }
    try {
        var card2 = server.GetPlayerCard({ PlayFabId: playerId });
        return (card2 && (card2.DisplayName || card2.Name)) || "";
    } catch (e2) { return ""; }
}

handlers.ParlexFindPlayer = function (args, context) {
    var query = trimText(args && args.Query);
    if (query.length < 3 || query.length > 25) return { Error: "Type 3 to 25 characters to search" };

    var found = {};   // PlayFabId -> { PlayFabId, DisplayName, rank }
    var lower = query.toLowerCase();

    // An id pasted from a profile: exact lookup first.
    if (looksLikeId(query)) {
        try {
            var byId = server.ListPlayers({ Search: query, Limit: 1 });
            var p0 = byId && byId.Players && byId.Players[0];
            if (p0 && !p0.Banned) found[p0.PlayFabId] = { PlayFabId: p0.PlayFabId, DisplayName: p0.DisplayName || "", rank: 0 };
        } catch (e) {
            // No ListPlayers here: accept the id only if a profile card really exists for it.
            try {
                var card = server.GetPlayerCard({ PlayFabId: query });
                var nm = card && (card.DisplayName || card.Name);
                if (nm) found[query] = { PlayFabId: query, DisplayName: nm, rank: 0 };
            } catch (e2) { /* not a player id */ }
        }
    }

    var list = null;
    try {
        list = server.ListPlayers({ Search: query, Limit: 20 });
    } catch (e3) {
        if (!Object.keys(found).length) {
            // Diagnostics: what does this Cloud Script sandbox actually offer? (shown in the game console)
            var names = [];
            try { for (var k in server) names.push(k); } catch (e4) { /* ignore */ }
            var extra = [];
            try { if (typeof http !== "undefined") extra.push("http"); } catch (e5) { /* ignore */ }
            try { if (typeof log !== "undefined") extra.push("log"); } catch (e6) { /* ignore */ }
            return {
                Error: "Player search is not available: " + (e3 && e3.message ? e3.message : e3),
                ServerFunctions: names.join(","),
                Globals: extra.join(",")
            };
        }
    }
    var players = (list && list.Players) || [];
    for (var i = 0; i < players.length; i++) {
        var p = players[i];
        if (!p || !p.PlayFabId || p.Banned) continue;
        var name = p.DisplayName || "";
        var l = name.toLowerCase();
        var rank = 3;
        if (l === lower) rank = 1;
        else if (l.indexOf(lower) === 0) rank = 2;
        else if (l.indexOf(lower) >= 0) rank = 3;
        else if (!found[p.PlayFabId]) continue;   // matched something that is not shown (e.g. id): skip
        if (!found[p.PlayFabId]) found[p.PlayFabId] = { PlayFabId: p.PlayFabId, DisplayName: name, rank: rank };
    }

    var out = [];
    for (var id in found) {
        if (id === currentPlayerId) continue;
        out.push(found[id]);
    }
    out.sort(function (a, b) {
        if (a.rank !== b.rank) return a.rank - b.rank;
        return a.DisplayName < b.DisplayName ? -1 : (a.DisplayName > b.DisplayName ? 1 : 0);
    });
    out = out.slice(0, 8).map(function (p) {
        // Never invent a name: no DisplayName means the player has not picked one.
        return { PlayFabId: p.PlayFabId, DisplayName: p.DisplayName || "", HasName: !!p.DisplayName };
    });
    return { Players: out };
};

function friendIds(playerId) {
    var res = server.GetFriendsList({ PlayFabId: playerId });
    var out = [];
    var list = (res && res.Friends) || [];
    for (var i = 0; i < list.length; i++) {
        var f = list[i];
        var id = f.FriendPlayFabId || f.PlayFabId || f.FriendId;
        if (id) out.push(id);
    }
    return out;
}

// One read for a player's thread with another player plus their chat index.
function readChatPair(ownerId, otherId) {
    var key = "ParlexChat." + otherId;
    var thread = [], index = {};
    try {
        var data = server.GetUserInternalData({ PlayFabId: ownerId, Keys: [key, "ParlexChatIndex"] });
        var d = (data && data.Data) || {};
        var parse = function (e) {
            if (!e) return null;
            var raw = (typeof e === "object" && e.Value !== undefined) ? e.Value : e;
            try { return JSON.parse(raw); } catch (x) { return null; }
        };
        var t = parse(d[key]);
        if (t instanceof Array) thread = t;
        var ix = parse(d.ParlexChatIndex);
        if (ix && typeof ix === "object" && !(ix instanceof Array)) index = ix;
    } catch (e) { /* start empty */ }
    return { key: key, thread: thread, index: index };
}

// Adds the message to one side's thread/index and writes both keys with a single call.
function writeChatPair(ownerId, otherId, pair, otherName, msg, unreadDelta) {
    pair.thread.push(msg);
    if (pair.thread.length > CHAT_KEEP) pair.thread = pair.thread.slice(pair.thread.length - CHAT_KEEP);
    var entry = pair.index[otherId] || { Name: "", Last: "", LastTime: 0, Unread: 0 };
    if (otherName) entry.Name = otherName;
    entry.Last = msg.Text;
    entry.LastTime = msg.Time;
    entry.Unread = (entry.Unread || 0) + unreadDelta;
    pair.index[otherId] = entry;
    var update = {};
    update[pair.key] = JSON.stringify(pair.thread);
    update.ParlexChatIndex = JSON.stringify(pair.index);
    server.UpdateUserInternalData({ PlayFabId: ownerId, Data: update });
}

handlers.ParlexSendChat = function (args, context) {
    var to = trimText(args && args.To);
    var text = trimText(args && args.Text);
    if (!to || to === currentPlayerId) return { Error: "Pick a friend to message" };
    if (!text) return { Error: "Type a message first" };
    if (text.length > CHAT_MAX_LENGTH) return { Error: "Messages are at most " + CHAT_MAX_LENGTH + " characters" };

    var isFriend = false;
    try {
        isFriend = friendIds(currentPlayerId).indexOf(to) >= 0;
    } catch (e) {
        return { Error: "Could not check your friends list: " + (e && e.message ? e.message : e) };
    }
    if (!isFriend) return { Error: "You can only message friends" };

    var mine = readChatPair(currentPlayerId, to);
    var theirs = readChatPair(to, currentPlayerId);

    // Rate limit: send times (ms) live in the sender's index under "__rate" (no extra call).
    var now = Date.now();
    var recent = mine.index.__rate;
    if (!(recent instanceof Array)) recent = [];
    recent = recent.filter(function (t) { return now - t < 60000; });
    if (recent.length && now - recent[recent.length - 1] < CHAT_MIN_GAP_MS) return { Error: "You are sending too fast" };
    if (recent.length >= CHAT_PER_MINUTE) return { Error: "Too many messages, wait a moment" };
    recent.push(now);
    mine.index.__rate = recent;

    // Word filter: Clean is the text with listed words starred; Blocked is the refuse mode.
    try {
        if (typeof server.FilterText === "function") {
            var filtered = server.FilterText({ Text: text });
            if (filtered && filtered.Blocked) return { Error: "Message not allowed" };
            if (filtered && typeof filtered.Clean === "string" && filtered.Clean) text = filtered.Clean;
        }
    } catch (e2) { /* keep original */ }

    // Look names up only when the index has none yet.
    var theirEntry = mine.index[to];
    var theirName = (theirEntry && theirEntry.Name) || displayNameOf(to);
    var myEntry = theirs.index[currentPlayerId];
    var myName = (myEntry && myEntry.Name) || displayNameOf(currentPlayerId);

    var msg = { From: currentPlayerId, Text: text, Time: Math.floor(now / 1000) };
    writeChatPair(currentPlayerId, to, mine, theirName, msg, 0);
    writeChatPair(to, currentPlayerId, theirs, myName, msg, 1);
    return { Ok: true, Message: msg };
};

handlers.ParlexGetChats = function (args, context) {
    var index = readInternal(currentPlayerId, "ParlexChatIndex", {});
    var list = [];
    for (var id in index) {
        if (id.indexOf("__") === 0) continue;
        var e = index[id];
        list.push({ With: id, Name: e.Name || "", Last: e.Last || "", LastTime: e.LastTime || 0, Unread: e.Unread || 0 });
    }
    list.sort(function (a, b) { return b.LastTime - a.LastTime; });
    return { Conversations: list };
};

handlers.ParlexGetChat = function (args, context) {
    var other = trimText(args && args.With);
    if (!other) return { Error: "Pick a friend" };
    var thread = readInternal(currentPlayerId, "ParlexChat." + other, []);
    return { Messages: thread instanceof Array ? thread : [] };
};

handlers.ParlexMarkChatRead = function (args, context) {
    var other = trimText(args && args.With);
    if (!other) return { Error: "Pick a friend" };
    var index = readInternal(currentPlayerId, "ParlexChatIndex", {});
    if (index[other] && index[other].Unread) {
        index[other].Unread = 0;
        writeInternal(currentPlayerId, "ParlexChatIndex", index);
    }
    return { Ok: true };
};
