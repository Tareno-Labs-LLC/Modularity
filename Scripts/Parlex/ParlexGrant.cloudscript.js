// ParlexGrant Cloud Script - the server half of ParlexGrant (include/ParlexServicesScriptApi.h).
//
// Paste this into your game's Cloud Script page on the Parlex dashboard, upload it as
// a revision, dry-run it as a player, then make it live.
//
// A game build can never be trusted to say what it is owed: a modified build can call
// these handlers with any arguments. So every handler here only grants what the lists
// below allow, in the amounts they allow. Anything that needs a real reason (a quest,
// a match result) should check that reason here, from data the player cannot write
// (internal data, statistics written by your server), before granting.

// Items a player may be granted by the game, per catalog ("" = the default catalog).
// Never put moderation, ban or developer items here.
var GRANTABLE_ITEMS = {
    "": [],
    "cosmetics": []
};

// Currency the game may add per call, and per day, by currency code.
var CURRENCY_LIMITS = {
    // "GC": { perCall: 50, perDay: 500 }
};

// Statistics the game may write, with the largest value it may set. Raising a stat
// by more than maxStep in one call is refused.
var STAT_LIMITS = {
    // "wins": { max: 100000, maxStep: 1 }
};

function today() { return new Date().toISOString().substring(0, 10); }

function allowedItems(catalog) {
    var list = GRANTABLE_ITEMS[catalog || ""];
    return list || [];
}

handlers.ParlexGrantItems = function (args, context) {
    var catalog = (args && args.Catalog) || "";
    var ids = (args && args.ItemIds) || [];
    if (!ids.length || ids.length > 10) return { Error: "Grant 1 to 10 items at a time" };
    var allowed = allowedItems(catalog);
    for (var i = 0; i < ids.length; i++) {
        if (allowed.indexOf(ids[i]) < 0) return { Error: "Item " + ids[i] + " is not grantable from the game" };
    }
    var req = { PlayFabId: currentPlayerId, ItemIds: ids };
    if (catalog) req.CatalogVersion = catalog;
    var result = server.GrantItemsToUser(req);
    log.info("Granted " + ids.join(",") + " to " + currentPlayerId);
    return { Ok: true, Result: result };
};

handlers.ParlexAddCurrency = function (args, context) {
    var code = args && args.VirtualCurrency;
    var amount = Math.floor((args && args.Amount) || 0);
    var limit = CURRENCY_LIMITS[code];
    if (!limit) return { Error: "Currency " + code + " is not grantable from the game" };
    if (amount <= 0 || amount > limit.perCall) return { Error: "Amount must be 1 to " + limit.perCall };

    // Daily cap, kept in internal data the player cannot read or write.
    var key = "ParlexGrant." + code + "." + today();
    var data = server.GetUserInternalData({ PlayFabId: currentPlayerId, Keys: [key] });
    var given = 0;
    if (data && data.Data && data.Data[key]) given = parseInt(data.Data[key].Value || data.Data[key], 10) || 0;
    if (given + amount > limit.perDay) return { Error: "Daily limit reached" };
    var update = {};
    update[key] = String(given + amount);
    server.UpdateUserInternalData({ PlayFabId: currentPlayerId, Data: update });

    var result = server.AddUserVirtualCurrency({ PlayFabId: currentPlayerId, VirtualCurrency: code, Amount: amount });
    return { Ok: true, Balance: result && result.Balance };
};

handlers.ParlexUpdateStats = function (args, context) {
    var stats = (args && args.Statistics) || [];
    if (!stats.length || stats.length > 10) return { Error: "Send 1 to 10 statistics" };
    var names = [];
    for (var i = 0; i < stats.length; i++) {
        var limit = STAT_LIMITS[stats[i].StatisticName];
        if (!limit) return { Error: "Statistic " + stats[i].StatisticName + " is not writable from the game" };
        names.push(stats[i].StatisticName);
    }
    var current = {};
    var got = server.GetPlayerStatistics({ PlayFabId: currentPlayerId, StatisticNames: names });
    var list = (got && got.Statistics) || [];
    for (var j = 0; j < list.length; j++) current[list[j].StatisticName] = list[j].Value || 0;

    for (var k = 0; k < stats.length; k++) {
        var s = stats[k];
        var lim = STAT_LIMITS[s.StatisticName];
        var value = Math.floor(s.Value || 0);
        var before = current[s.StatisticName] || 0;
        if (value < 0 || value > lim.max) return { Error: s.StatisticName + " must be 0 to " + lim.max };
        if (value - before > lim.maxStep) return { Error: s.StatisticName + " can rise by at most " + lim.maxStep };
    }
    server.UpdatePlayerStatistics({ PlayFabId: currentPlayerId, Statistics: stats });
    return { Ok: true };
};

// ---------------------------------------------------------------------------
// Daily login rewards (ParlexDaily with "Daily From Cloud Script" on in ParlexManager).
//
// One claim per UTC day. Claiming on consecutive days raises the streak and walks
// through DAILY_REWARDS; after the last day it starts again from day 1. Missing a day
// resets the streak when RESET_STREAK_ON_MISS is true. The server decides the day,
// so changing the device clock does nothing. Rewards are granted here, on the server,
// so they do not need to be in GRANTABLE_ITEMS or CURRENCY_LIMITS.
//
// (Parlex also has a built-in version on the dashboard's Daily rewards page that
// needs no code; ParlexDaily uses that one when the switch is off.)
// ---------------------------------------------------------------------------
var DAILY_REWARDS = [
    { VirtualCurrency: "GC", Amount: 50 },
    { VirtualCurrency: "GC", Amount: 75 },
    { VirtualCurrency: "GC", Amount: 100 },
    { VirtualCurrency: "GC", Amount: 125 },
    { VirtualCurrency: "GC", Amount: 150 },
    { VirtualCurrency: "GC", Amount: 200 },
    { VirtualCurrency: "GC", Amount: 300 }
    // An item day: { ItemId: "Tophat", Catalog: "cosmetics", Label: "Top Hat" }
];
var RESET_STREAK_ON_MISS = true;
var DAILY_KEY = "ParlexDailyLogin";

function utcDay() { return Math.floor(Date.now() / 86400000); }

function rewardLabel(r) {
    if (r.Label) return r.Label;
    if (r.ItemId) return r.ItemId;
    return r.Amount + " " + r.VirtualCurrency;
}

function readDaily() {
    var got = server.GetUserInternalData({ PlayFabId: currentPlayerId, Keys: [DAILY_KEY] });
    var raw = got && got.Data && got.Data[DAILY_KEY];
    if (raw && typeof raw === "object") raw = raw.Value;
    try { return raw ? JSON.parse(raw) : { LastDay: -1, Streak: 0 }; } catch (e) { return { LastDay: -1, Streak: 0 }; }
}

// The state the game sees, in the same shape as Parlex's GetDailyReward.
function dailyStatus(state) {
    var today = utcDay();
    var canClaim = state.LastDay !== today;
    var continues = state.LastDay === today - 1 || !RESET_STREAK_ON_MISS;
    var streak = canClaim ? (continues ? state.Streak : 0) : state.Streak;
    // Today's reward: the next day when unclaimed, the one just claimed otherwise.
    var index = canClaim ? streak % DAILY_REWARDS.length : Math.max(0, streak - 1) % DAILY_REWARDS.length;
    var rewards = [];
    for (var i = 0; i < DAILY_REWARDS.length; i++) rewards.push({ Day: i + 1, Label: rewardLabel(DAILY_REWARDS[i]) });
    return {
        Enabled: DAILY_REWARDS.length > 0,
        CanClaim: canClaim && DAILY_REWARDS.length > 0,
        Streak: streak,
        DayIndex: index,
        Cycle: DAILY_REWARDS.length,
        Rewards: rewards,
        SecondsToNext: canClaim ? 0 : Math.max(0, Math.floor(((today + 1) * 86400000 - Date.now()) / 1000))
    };
}

handlers.ParlexGetDailyLogin = function (args, context) {
    return dailyStatus(readDaily());
};

handlers.ParlexClaimDailyLogin = function (args, context) {
    var state = readDaily();
    var status = dailyStatus(state);
    if (!status.Enabled) return { Error: "Daily rewards are off" };
    if (!status.CanClaim) return { Error: "Already claimed today" };

    var reward = DAILY_REWARDS[status.DayIndex];
    // Save first so a second call in the same moment cannot claim twice.
    var next = { LastDay: utcDay(), Streak: status.Streak + 1 };
    var update = {};
    update[DAILY_KEY] = JSON.stringify(next);
    server.UpdateUserInternalData({ PlayFabId: currentPlayerId, Data: update });

    if (reward.ItemId) {
        var req = { PlayFabId: currentPlayerId, ItemIds: [reward.ItemId] };
        if (reward.Catalog) req.CatalogVersion = reward.Catalog;
        server.GrantItemsToUser(req);
    } else {
        server.AddUserVirtualCurrency({ PlayFabId: currentPlayerId, VirtualCurrency: reward.VirtualCurrency, Amount: reward.Amount });
    }
    log.info("Daily login day " + (status.DayIndex + 1) + " to " + currentPlayerId);

    var after = dailyStatus(next);
    after.Reward = rewardLabel(reward);
    return after;
};
