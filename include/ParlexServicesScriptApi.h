#pragma once

// Parlex services for ModuCPP - the Parlex 1.22 features on top of ParlexScriptApi.h.
// Included by ParlexScriptApi.h, so `add Parlex;` brings in everything here too.
//
//   ParlexAccount     profile card, username, description, picture, language +
//                     localized texts, appearance (online / offline / do-not-disturb),
//                     badges and tags
//   ParlexStanding    good / limited / banned, with reasons and ban appeals
//   ParlexWallet      currency balances and inventory (shared by every script)
//   ParlexModeration  moderator / ban / limit items and item-driven tags
//   ParlexGrant       item, catalog item, currency and statistic grants through
//                     Cloud Script (a game can never grant to itself directly)
//   ParlexCloud       Cloud Script calls with the script's own error surfaced
//   ParlexDaily       the daily login reward calendar and claiming
//   ParlexEvents      events and seasons (sales, bonus days, leaderboard seasons)
//   ParlexMessages    player messages; the latest one doubles as an announcement
//   ParlexParty       parties that follow the leader's Photon room
//   ParlexPlayers     find players by display name (Find / LastResults), resolve ids to
//                     names (Resolve / DisplayFor); needs ParlexSocial.cloudscript.js
//   ParlexChat        friend DMs (Send / RefreshInbox / Load / MarkRead / Messages /
//                     Conversations / UnreadTotal); needs ParlexSocial.cloudscript.js
//   ParlexServerApi   secret-key /Server/ calls - dedicated servers and tools only
//
// Cached data lives in SharedValues (every script sees the same account, wallet,
// party...). Each facade has Revision() so a script can redraw only when it changed.
// Listeners (OnChanged...) fire in the script that received the response, like the
// rest of the Parlex API.

#include "ParlexScriptApi.h"

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

namespace ModuCPP {

enum class ParlexAppearance { Online = 0, Offline = 1, DoNotDisturb = 2 };
enum class ParlexStandingLevel { Good = 0, Limited = 1, Banned = 2 };

struct ParlexBadge {
    std::string Id, Name, Description, Icon, Color;
    Json Raw;
};

struct ParlexItem {
    std::string Id, InstanceId, Name, Catalog;
    int Count = 1;
    int Uses = 0;
    Json Raw;
};

struct ParlexMessage {
    int Id = 0;
    std::string Title, Body, Sent, From;
    bool Read = false;
    double SentUnix = 0.0;
    std::string Text() const { return Title.empty() ? Body : (Body.empty() ? Title : Title + ": " + Body); }
};

struct ParlexEventInfo {
    std::string Id, Name, Kind, Description, Statistic, Starts, Ends;
    double StartsUnix = 0.0, EndsUnix = 0.0;
    bool Live = false;
    Json Raw;
};

struct ParlexPartyMember {
    std::string Id, Name, Room;
    bool Leader = false, Online = false;
};

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------
namespace parlex_detail {

inline Json ReadJson(const char* key) {
    const std::string raw = Read(key);
    return raw.empty() ? Json() : Json::Parse(raw);
}
inline void WriteJson(const char* key, const Json& value) { Write(key, value.Dump()); }

// The first non-empty string among several spellings of a field.
inline std::string Str(const Json& o, std::initializer_list<const char*> names) {
    for (const char* n : names) {
        const Json& v = o[n];
        if (!v.IsNull() && !v.IsArray() && !v.IsObject()) {
            const std::string s = v.AsString();
            if (!s.empty()) return s;
        }
    }
    return std::string();
}
inline int Int(const Json& o, std::initializer_list<const char*> names, int fallback) {
    for (const char* n : names) {
        const Json& v = o[n];
        if (v.IsNumber()) return v.AsInt();
        if (v.IsString() && !v.AsString().empty()) return std::atoi(v.AsString().c_str());
    }
    return fallback;
}

inline std::vector<std::string> SplitCsv(const std::string& csv) {
    std::vector<std::string> out;
    size_t start = 0;
    while (start <= csv.size()) {
        const size_t comma = csv.find(',', start);
        std::string part = csv.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
        while (!part.empty() && part.front() == ' ') part.erase(part.begin());
        part = Trim(part);
        if (!part.empty()) out.push_back(part);
        if (comma == std::string::npos) break;
        start = comma + 1;
    }
    return out;
}
inline std::string JoinCsv(const std::vector<std::string>& parts) {
    std::string out;
    for (const auto& p : parts) {
        if (p.empty()) continue;
        if (!out.empty()) out += ",";
        out += p;
    }
    return out;
}
inline bool SameText(const std::string& a, const std::string& b) { return Lower(a) == Lower(b); }

inline std::string Countdown(double seconds) {
    if (seconds <= 0.0) return "now";
    const long long t = static_cast<long long>(seconds);
    if (t >= 86400) return std::to_string(t / 86400) + "d " + std::to_string((t / 3600) % 24) + "h";
    if (t >= 3600) return std::to_string(t / 3600) + "h " + std::to_string((t / 60) % 60) + "m";
    if (t >= 60) return std::to_string(t / 60) + "m " + std::to_string(t % 60) + "s";
    return std::to_string(t) + "s";
}

// Listeners for the facades in this header, dropped when a new play session starts.
struct ServicesState {
    std::string epoch;
    int nextHandle = 100000;
    std::map<int, std::function<void()>> accountChanged, walletChanged, partyChanged;
    std::map<int, std::function<void(const std::string&, const std::string&)>> partyInvite;
    std::map<int, std::function<void(const std::string&)>> partyLeaderRoom;
    std::set<std::string> seenInvites;
    std::string serverKey;
    bool accountLoading = false, walletLoading = false, partyLoading = false, dailyLoading = false,
         eventsLoading = false, messagesLoading = false, badgesLoading = false;
    bool playersSearching = false, chatLoading = false;   // ParlexPlayers / ParlexChat requests in flight
    double chatLastLoad = 0.0;
    double partyLastLoad = 0.0, walletLastLoad = 0.0, dailyLastLoad = 0.0, eventsLastLoad = 0.0,
           messagesLastLoad = 0.0, accountLastLoad = 0.0;
};

inline ServicesState& Services() {
    static ServicesState state;
    const std::string& epoch = Module().epoch;  // creates the session epoch if needed
    if (state.epoch != epoch) {
        state = ServicesState();
        state.epoch = epoch;
    }
    return state;
}

template <typename Map, typename Fn>
inline int AddListener(Map& map, Fn fn) {
    auto& s = Services();
    const int h = s.nextHandle++;
    map[h] = std::move(fn);
    return h;
}

}  // namespace parlex_detail

// ---------------------------------------------------------------------------
// ParlexCloud - Cloud Script. A 200 reply can still carry the script's own error
// ({"Error": {"Error": "CloudScriptNotFound", "Message": ...}}); Run turns that
// into r.Ok == false so callers only check one flag.
// ---------------------------------------------------------------------------
struct ParlexCloudFacade {
    void Run(const std::string& function, Json args, ParlexCallback done) const {
        Parlex.ExecuteFunction(function, std::move(args), [done](const ParlexResult& r) {
            ParlexResult out = r;
            const Json& err = r.Get("Error");
            if (r.Ok && err.IsObject() && !err.Empty()) {
                out.Ok = false;
                out.ErrorName = err["Error"].AsString("CloudScriptError");
                out.Error = err["Message"].AsString(out.ErrorName);
            } else if (r.Ok && err.IsString() && !err.AsString().empty()) {
                out.Ok = false;
                out.ErrorName = "CloudScriptError";
                out.Error = err.AsString();
            } else if (r.Ok) {
                // A handler that refuses returns {"Error": "..."} as its result
                // (Scripts/Parlex/ParlexGrant.cloudscript.js does).
                const Json& refused = r.Get("FunctionResult")["Error"];
                if (refused.IsString() && !refused.AsString().empty()) {
                    out.Ok = false;
                    out.ErrorName = "Refused";
                    out.Error = refused.AsString();
                }
            }
            if (done) done(out);
        });
    }
    // What the handler returned.
    static const Json& Result(const ParlexResult& r) { return r.Get("FunctionResult"); }
    static std::vector<std::string> Logs(const ParlexResult& r) {
        std::vector<std::string> out;
        for (const Json& l : r.GetList("Logs")) out.push_back(l.IsObject() ? l["Message"].AsString(l.Dump()) : l.AsString());
        return out;
    }
};
inline const ParlexCloudFacade ParlexCloud{};

// ---------------------------------------------------------------------------
// ParlexWallet - balances + inventory, one GetUserInventory call fills both.
// ---------------------------------------------------------------------------
struct ParlexWalletFacade {
    bool Loaded() const { return parlex_detail::Exists("wallet.inv") && !parlex_detail::Read("wallet.inv").empty(); }
    unsigned int Revision() const { return parlex_detail::Revision("wallet.inv"); }
    Json Data() const { return parlex_detail::ReadJson("wallet.inv"); }

    int Balance(const std::string& currency) const { return Data().Get("VirtualCurrency")[currency].AsInt(0); }
    std::vector<std::pair<std::string, int>> Balances() const {
        std::vector<std::pair<std::string, int>> out;
        const Json d = Data();
        const Json& vc = d["VirtualCurrency"];
        for (size_t i = 0; i < vc.Keys().size(); ++i) out.emplace_back(vc.Keys()[i], vc.Values()[i].AsInt(0));
        return out;
    }
    // First currency code, handy when a game has only one.
    std::string MainCurrency() const {
        const auto all = Balances();
        return all.empty() ? std::string() : all.front().first;
    }

    std::vector<ParlexItem> Items() const {
        std::vector<ParlexItem> out;
        const Json d = Data();
        for (const Json& o : d["Inventory"].Items()) {
            ParlexItem item;
            item.Id = parlex_detail::Str(o, {"ItemId", "Id"});
            if (item.Id.empty()) continue;
            item.InstanceId = parlex_detail::Str(o, {"ItemInstanceId", "InstanceId"});
            item.Name = parlex_detail::Str(o, {"DisplayName", "Name"});
            item.Catalog = parlex_detail::Str(o, {"CatalogVersion", "Catalog"});
            item.Count = parlex_detail::Int(o, {"RemainingCount", "Count"}, 1);
            item.Uses = parlex_detail::Int(o, {"RemainingUses", "Uses"}, 0);
            item.Raw = o;
            out.push_back(std::move(item));
        }
        return out;
    }
    // Item ids are matched without case so "moderator" finds "Moderator".
    bool Owns(const std::string& itemId) const { return Count(itemId) > 0; }
    int Count(const std::string& itemId) const {
        int n = 0;
        for (const auto& it : Items()) if (parlex_detail::SameText(it.Id, itemId)) n += it.Count > 0 ? it.Count : 1;
        return n;
    }
    std::string InstanceOf(const std::string& itemId) const {
        for (const auto& it : Items()) if (parlex_detail::SameText(it.Id, itemId)) return it.InstanceId;
        return std::string();
    }

    void Refresh(ParlexCallback done = ParlexCallback()) const;
    bool Due(float everySeconds) const {
        const auto& s = parlex_detail::Services();
        return Parlex.LoggedIn() && !s.walletLoading && parlex_detail::NowUnix() - s.walletLastLoad >= everySeconds;
    }

    // Purchases go through the server's price; the wallet refreshes afterwards.
    void Purchase(const std::string& itemId, const std::string& currency, ParlexCallback done = ParlexCallback()) const;
    void Consume(const std::string& itemId, int count, ParlexCallback done = ParlexCallback()) const;
    void RedeemCoupon(const std::string& code, ParlexCallback done = ParlexCallback()) const;

    int OnChanged(std::function<void()> fn) const { return parlex_detail::AddListener(parlex_detail::Services().walletChanged, std::move(fn)); }
    void Off(int handle) const { parlex_detail::Services().walletChanged.erase(handle); }
};
inline const ParlexWalletFacade ParlexWallet{};

// ---------------------------------------------------------------------------
// ParlexModeration - inventory items that mean something to the game.
//   Moderator items: owning one makes IsModerator() true (same as ParlexModerator).
//   Ban items:       owning one puts the player in Banned standing.
//   Limit items:     owning one puts the player in Limited standing.
//   Tag items:       "ItemId=Tag" pairs, e.g. "Permissive-Admin=Admin,Tester=Tester".
// Lists are comma separated and shared by every script (ParlexManager sets them).
// These are client-side checks for UI and game rules; real enforcement (bans,
// mutes, kicks) is done by the Parlex server.
// ---------------------------------------------------------------------------
struct ParlexModerationFacade {
    void SetModeratorItems(const std::string& csv) const { ParlexModerator.SetItemIds(csv); }
    void SetBanItems(const std::string& csv) const { parlex_detail::Write("mod.banItems", csv); Recompute(); }
    void SetLimitItems(const std::string& csv) const { parlex_detail::Write("mod.limitItems", csv); Recompute(); }
    void SetTagItems(const std::string& pairsCsv) const { parlex_detail::Write("mod.tagItems", pairsCsv); }
    std::vector<std::string> ModeratorItems() const { return parlex_detail::SplitCsv(ParlexModerator.ItemIds()); }
    std::vector<std::string> BanItems() const { return parlex_detail::SplitCsv(parlex_detail::Read("mod.banItems")); }
    std::vector<std::string> LimitItems() const { return parlex_detail::SplitCsv(parlex_detail::Read("mod.limitItems")); }

    bool IsModerator() const { return ParlexModerator.IsModerator(); }
    // The configured moderator items the player owns (an item id can name a scene
    // object; ParlexManager switches those objects on for their owners).
    std::vector<std::string> OwnedModeratorItems() const { return Owned(ModeratorItems()); }
    std::string BanItem() const { const auto v = Owned(BanItems()); return v.empty() ? std::string() : v.front(); }
    std::string LimitItem() const { const auto v = Owned(LimitItems()); return v.empty() ? std::string() : v.front(); }
    bool HasBanItem() const { return !BanItem().empty(); }
    bool HasLimitItem() const { return !LimitItem().empty(); }

    // Tags given by owned items, in configuration order.
    std::vector<std::string> ItemTags() const {
        std::vector<std::string> out;
        for (const auto& pair : parlex_detail::SplitCsv(parlex_detail::Read("mod.tagItems"))) {
            const size_t eq = pair.find('=');
            const std::string item = parlex_detail::Trim(pair.substr(0, eq));
            std::string tag = eq == std::string::npos ? item : pair.substr(eq + 1);
            while (!tag.empty() && tag.front() == ' ') tag.erase(tag.begin());
            if (!item.empty() && !tag.empty() && ParlexWallet.Owns(item)) out.push_back(parlex_detail::Trim(tag));
        }
        return out;
    }

    // Re-derive the moderator flag from the cached wallet (the wallet calls this).
    void Recompute() const {
        if (!ParlexWallet.Loaded()) return;
        std::string seen;
        for (const auto& it : ParlexWallet.Items()) seen += (seen.empty() ? "" : ",") + it.Id;
        parlex_detail::Write("mod.seen", seen);
        const bool mod = !OwnedModeratorItems().empty();
        if (mod != ParlexModerator.IsModerator() || !parlex_detail::Exists("mod.active")) parlex_detail::Write("mod.active", mod ? "1" : "");
    }

private:
    std::vector<std::string> Owned(const std::vector<std::string>& ids) const {
        std::vector<std::string> out;
        for (const auto& id : ids) if (ParlexWallet.Owns(id)) out.push_back(id);
        return out;
    }
};
inline const ParlexModerationFacade ParlexModeration{};

inline void ParlexWalletFacade::Refresh(ParlexCallback done) const {
    auto& s = parlex_detail::Services();
    if (s.walletLoading || !Parlex.LoggedIn()) {
        if (done) done(ParlexResult::Failure(Parlex.LoggedIn() ? "Busy" : "NotSignedIn", "The wallet is already loading or nobody is signed in"));
        return;
    }
    s.walletLoading = true;
    s.walletLastLoad = parlex_detail::NowUnix();
    Parlex.GetInventory([done](const ParlexResult& r) {
        auto& s1 = parlex_detail::Services();
        s1.walletLoading = false;
        if (r.Ok) {
            Json keep = Json::Object();
            keep["VirtualCurrency"] = r.Get("VirtualCurrency").IsObject() ? r.Get("VirtualCurrency") : Json::Object();
            keep["Inventory"] = r.Get("Inventory").IsArray() ? r.Get("Inventory") : Json::Array();
            const std::string next = keep.Dump();
            if (next != parlex_detail::Read("wallet.inv")) {
                parlex_detail::Write("wallet.inv", next);
                ParlexModeration.Recompute();
                parlex_detail::Fire(s1.walletChanged);
            }
        }
        if (done) done(r);
    });
}

inline void ParlexWalletFacade::Purchase(const std::string& itemId, const std::string& currency, ParlexCallback done) const {
    Parlex.Purchase(itemId, currency, [done](const ParlexResult& r) {
        if (r.Ok) ParlexWallet.Refresh();
        if (done) done(r);
    });
}
inline void ParlexWalletFacade::Consume(const std::string& itemId, int count, ParlexCallback done) const {
    const std::string instance = InstanceOf(itemId);
    if (instance.empty()) {
        if (done) done(ParlexResult::Failure("NotFound", "The player does not own " + itemId));
        return;
    }
    Parlex.ConsumeItem(instance, count, [done](const ParlexResult& r) {
        if (r.Ok) ParlexWallet.Refresh();
        if (done) done(r);
    });
}
inline void ParlexWalletFacade::RedeemCoupon(const std::string& code, ParlexCallback done) const {
    Parlex.RedeemCoupon(code, [done](const ParlexResult& r) {
        if (r.Ok) ParlexWallet.Refresh();
        if (done) done(r);
    });
}

// ---------------------------------------------------------------------------
// ParlexGrant - give items, catalog items, currency and statistics.
//
// A game build can never grant to its own player (a modified build would grant
// itself everything), so these call Cloud Script handlers that decide on the
// server. Paste Scripts/Parlex/ParlexGrant.cloudscript.js into the dashboard's
// Cloud Script page (it only grants what its allow lists permit) or point the
// function names at your own handlers with SetFunctions. Dedicated servers with a
// secret key use ParlexServerApi instead.
// ---------------------------------------------------------------------------
struct ParlexGrantFacade {
    void SetFunctions(const std::string& items, const std::string& currency, const std::string& stats) const {
        parlex_detail::Write("grant.fnItems", items);
        parlex_detail::Write("grant.fnCurrency", currency);
        parlex_detail::Write("grant.fnStats", stats);
    }
    std::string ItemsFunction() const { return parlex_detail::Read("grant.fnItems", "ParlexGrantItems"); }
    std::string CurrencyFunction() const { return parlex_detail::Read("grant.fnCurrency", "ParlexAddCurrency"); }
    std::string StatsFunction() const { return parlex_detail::Read("grant.fnStats", "ParlexUpdateStats"); }

    void Items(const std::vector<std::string>& itemIds, const std::string& catalog, ParlexCallback done = ParlexCallback()) const {
        Json args = Json::Map({{"ItemIds", Json(itemIds)}});
        if (!catalog.empty()) args["Catalog"] = catalog;
        ParlexCloud.Run(ItemsFunction(), std::move(args), [done](const ParlexResult& r) {
            if (r.Ok) ParlexWallet.Refresh();
            if (done) done(r);
        });
    }
    void Item(const std::string& itemId, ParlexCallback done = ParlexCallback()) const { Items({itemId}, std::string(), std::move(done)); }
    // An item from a named catalog (a game can have up to 30 catalogs).
    void CatalogItem(const std::string& catalog, const std::string& itemId, ParlexCallback done = ParlexCallback()) const {
        Items({itemId}, catalog, std::move(done));
    }
    void Currency(const std::string& currency, int amount, ParlexCallback done = ParlexCallback()) const {
        ParlexCloud.Run(CurrencyFunction(), Json::Map({{"VirtualCurrency", currency}, {"Amount", amount}}), [done](const ParlexResult& r) {
            if (r.Ok) ParlexWallet.Refresh();
            if (done) done(r);
        });
    }
    void Stat(const std::string& name, double value, ParlexCallback done = ParlexCallback()) const {
        Json stats = Json::Object();
        stats[name] = value;
        Stats(stats, std::move(done));
    }
    // {"wins": 3, "level": 7}
    void Stats(const Json& values, ParlexCallback done = ParlexCallback()) const {
        Json list = Json::Array();
        for (size_t i = 0; i < values.Keys().size(); ++i) {
            list.Push(Json::Map({{"StatisticName", values.Keys()[i]}, {"Value", values.Values()[i]}}));
        }
        RunStats(Json::Map({{"Statistics", list}}), std::move(done));
    }
    void RunStats(Json args, ParlexCallback done) const;  // refreshes ParlexAccount after
    // Developer cosmetics for players marked as developers (checked on the server).
    void DeveloperItems(ParlexCallback done = ParlexCallback()) const {
        Parlex.ClaimDeveloperItems([done](const ParlexResult& r) {
            if (r.Ok && !r.GetList("Granted").empty()) ParlexWallet.Refresh();
            if (done) done(r);
        });
    }
};
inline const ParlexGrantFacade ParlexGrant{};

// ---------------------------------------------------------------------------
// ParlexAccount - the signed-in player's profile, customization and presence.
// ---------------------------------------------------------------------------
struct ParlexAccountFacade {
    // --- Profile card (GetPlayerCard for yourself) -------------------------
    bool Loaded() const { return !parlex_detail::Read("account.card").empty(); }
    unsigned int Revision() const {
        return parlex_detail::Revision("account.card") + parlex_detail::Revision("account.badges") +
               parlex_detail::Revision("account.lang") + parlex_detail::Revision("account.appearance");
    }
    Json Card() const { return parlex_detail::ReadJson("account.card"); }
    std::string Name() const { const std::string n = Card()["Name"].AsString(); return n.empty() ? Parlex.DisplayName() : n; }
    // The name to show: the username, or "Player" + the last four characters of the id.
    std::string ShownName() const {
        const std::string n = Name();
        if (!n.empty()) return n;
        const std::string id = Parlex.PlayerId();
        return "Player " + (id.size() > 4 ? id.substr(id.size() - 4) : id);
    }
    std::string Picture() const { return Card()["Picture"].AsString(); }
    std::string Description() const { return Card()["Bio"].AsString(); }
    std::string Joined() const { return Card()["Joined"].AsString(); }
    std::string LastSeen() const { return Card()["LastSeen"].AsString(); }
    bool DiscordLinked() const { return Card()["DiscordLinked"].AsBool(false); }
    std::string DiscordName() const { return Card()["DiscordName"].AsString(); }
    int Reputation() const { return Card()["Reputation"].AsInt(0); }
    std::string ReputationLevel() const { return Card()["ReputationLevel"].AsString(); }

    // Statistics shown on the card (the ones the dashboard allows). Writing them is
    // a Cloud Script / server job: ParlexGrant.Stat or ParlexServerApi.
    Json Stats() const { return Card()["Stats"]; }
    double Stat(const std::string& name, double fallback = 0.0) const {
        const Json stats = Stats();
        if (stats.IsObject()) {
            const Json& v = stats[name];
            return v.IsNumber() ? v.AsNumber() : fallback;
        }
        for (const Json& s : stats.Items()) {
            if (!parlex_detail::SameText(parlex_detail::Str(s, {"Name", "StatisticName", "Statistic"}), name)) continue;
            const Json& v = s["Value"].IsNull() ? s["StatValue"] : s["Value"];
            return v.IsNumber() ? v.AsNumber() : std::strtod(v.AsString().c_str(), nullptr);
        }
        return fallback;
    }

    void Refresh(ParlexCallback done = ParlexCallback()) const;
    bool Due(float everySeconds) const {
        const auto& s = parlex_detail::Services();
        return Parlex.LoggedIn() && !s.accountLoading && parlex_detail::NowUnix() - s.accountLastLoad >= everySeconds;
    }

    // --- Username ----------------------------------------------------------
    // True once the card is loaded and the account has no name yet.
    bool NeedsUsername() const { return Loaded() && Card()["Name"].AsString().empty(); }
    // "" when the name is allowed locally (3 to 25 of letters, numbers, _ - . # and
    // space). The server also checks the word filter and that nobody else has it.
    static std::string CheckUsername(const std::string& name) {
        if (name.size() < 3) return "The name needs at least 3 characters.";
        if (name.size() > 25) return "The name can have at most 25 characters.";
        if (name.front() == ' ' || name.back() == ' ') return "The name cannot start or end with a space.";
        for (unsigned char ch : name) {
            if (std::isalnum(ch) || ch == '_' || ch == '-' || ch == '.' || ch == '#' || ch == ' ') continue;
            return "Use letters, numbers, spaces and _ - . # only.";
        }
        return std::string();
    }
    // A name from a pattern: each '#' becomes a random digit, {id} the last four
    // characters of the player id. "Player####" -> "Player4821".
    std::string MakeUsername(const std::string& pattern) const {
        std::string out;
        std::random_device rd;
        std::mt19937 rng(rd());
        std::uniform_int_distribution<int> digit(0, 9);
        const std::string id = Parlex.PlayerId();
        for (size_t i = 0; i < pattern.size(); ++i) {
            if (pattern.compare(i, 4, "{id}") == 0) { out += id.size() > 4 ? id.substr(id.size() - 4) : id; i += 3; }
            else if (pattern[i] == '#') out += static_cast<char>('0' + digit(rng));
            else out += pattern[i];
        }
        return out;
    }
    void SetUsername(const std::string& name, ParlexCallback done = ParlexCallback()) const;
    // Gives a nameless account a name from `pattern` (retries a taken name 3 times).
    void EnsureUsername(const std::string& pattern, ParlexCallback done = ParlexCallback()) const;

    // --- Description (bio) and picture -------------------------------------
    static std::string CheckDescription(const std::string& text) {
        return text.size() > 160 ? std::string("The description can have at most 160 characters.") : std::string();
    }
    void SetDescription(const std::string& text, ParlexCallback done = ParlexCallback()) const;
    // Parlex only accepts Meta and Discord image addresses (staff browsers load them).
    void SetPicture(const std::string& url, ParlexCallback done = ParlexCallback()) const;

    // --- Language + localized texts ----------------------------------------
    // The language Parlex picked (asked > saved for the player > game default).
    std::string Language() const { return parlex_detail::Read("account.lang"); }
    std::string DefaultLanguage() const { return parlex_detail::Read("account.langDefault"); }
    // Languages the game supports (added on the dashboard's Localization page).
    std::vector<std::string> Languages() const {
        std::vector<std::string> out;
        const Json langs = parlex_detail::ReadJson("account.languages");
        for (const Json& l : langs.Items()) out.push_back(l.AsString());
        return out;
    }
    bool Supports(const std::string& code) const {
        for (const auto& l : Languages()) if (parlex_detail::SameText(l, code)) return true;
        return false;
    }
    // The OS language as a code Parlex understands ("en", "pt-br", "zh-tw"), or "".
    static std::string DeviceLanguage() {
        const char* vars[] = {"LC_ALL", "LC_MESSAGES", "LANG", "LANGUAGE"};
        for (const char* v : vars) {
            const char* raw = std::getenv(v);
            if (!raw || !*raw) continue;
            std::string s = raw;
            s = s.substr(0, s.find_first_of(".@:"));
            if (s.empty() || s == "C" || s == "POSIX") continue;
            for (char& ch : s) ch = ch == '_' ? '-' : static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            // Regions only matter where the written language differs.
            if (s == "pt-br" || s == "zh-tw" || s == "zh-hk") return s;
            return s.substr(0, s.find('-'));
        }
        return std::string();
    }
    // Loads the texts for `language` ("" = saved / device language).
    void LoadTexts(const std::string& language = std::string(), ParlexCallback done = ParlexCallback()) const;
    // Saves the player's language on their account, then reloads the texts.
    void SetLanguage(const std::string& code, ParlexCallback done = ParlexCallback()) const;
    // A localized text by key, or the fallback (the key itself when none is given).
    std::string T(const std::string& key, const std::string& fallback = std::string()) const {
        const Json texts = parlex_detail::ReadJson("account.texts");
        const Json& v = texts[key];
        const std::string s = v.IsNull() ? std::string() : v.AsString();
        return s.empty() || s == key ? (fallback.empty() ? key : fallback) : s;
    }
    unsigned int TextsRevision() const { return parlex_detail::Revision("account.texts"); }

    // --- Appearance --------------------------------------------------------
    // Online and Offline are Parlex's friends-online privacy (Offline hides you from
    // friends). Do not disturb keeps you visible but holds back friend, party and
    // info pop-ups, and declines nothing on your behalf.
    ParlexAppearance Appearance() const {
        const std::string a = parlex_detail::Read("account.appearance");
        if (a == "offline") return ParlexAppearance::Offline;
        if (a == "dnd") return ParlexAppearance::DoNotDisturb;
        return ParlexAppearance::Online;
    }
    bool DoNotDisturb() const { return Appearance() == ParlexAppearance::DoNotDisturb; }
    static std::string AppearanceName(ParlexAppearance a) {
        switch (a) {
            case ParlexAppearance::Offline: return "Appear offline";
            case ParlexAppearance::DoNotDisturb: return "Do not disturb";
            default: return "Online";
        }
    }
    void SetAppearance(ParlexAppearance a, ParlexCallback done = ParlexCallback()) const;
    // Re-applies the appearance saved on this machine (or `fallback` the first time).
    void RestoreAppearance(ParlexAppearance fallback = ParlexAppearance::Online, ParlexCallback done = ParlexCallback()) const;

    // --- Badges and tags ---------------------------------------------------
    // Badges are made on the dashboard (Badges and tags) and given by staff. Tags
    // there are private to your team, so the game's tags are the badges plus the
    // tags of owned items (ParlexModeration.SetTagItems: "Permissive-Admin=Admin").
    void RefreshBadges(ParlexCallback done = ParlexCallback()) const;
    std::vector<ParlexBadge> Badges() const { return ParseBadges(parlex_detail::ReadJson("account.badges")); }
    bool HasBadge(const std::string& idOrName) const {
        for (const auto& b : Badges()) if (parlex_detail::SameText(b.Id, idOrName) || parlex_detail::SameText(b.Name, idOrName)) return true;
        return false;
    }
    std::vector<std::string> Tags() const {
        std::vector<std::string> out = ParlexModeration.ItemTags();
        for (const auto& b : Badges()) {
            const std::string t = b.Name.empty() ? b.Id : b.Name;
            bool dup = false;
            for (const auto& o : out) dup = dup || parlex_detail::SameText(o, t);
            if (!dup && !t.empty()) out.push_back(t);
        }
        return out;
    }
    bool HasTag(const std::string& tag) const {
        for (const auto& t : Tags()) if (parlex_detail::SameText(t, tag)) return true;
        return false;
    }
    // Badges of any player, from their card: ParlexAccount.ParseBadges(r.Get("Badges")).
    static std::vector<ParlexBadge> ParseBadges(const Json& list) {
        std::vector<ParlexBadge> out;
        for (const Json& o : list.Items()) {
            ParlexBadge b;
            if (o.IsObject()) {
                b.Id = parlex_detail::Str(o, {"Id", "BadgeId", "Key"});
                b.Name = parlex_detail::Str(o, {"Name", "Title", "Label"});
                b.Description = parlex_detail::Str(o, {"Description", "Text"});
                b.Icon = parlex_detail::Str(o, {"Icon", "Image", "Emoji"});
                b.Color = parlex_detail::Str(o, {"Color", "Colour"});
            } else {
                b.Id = b.Name = o.AsString();
            }
            b.Raw = o;
            if (!b.Id.empty() || !b.Name.empty()) out.push_back(std::move(b));
        }
        return out;
    }

    int OnChanged(std::function<void()> fn) const { return parlex_detail::AddListener(parlex_detail::Services().accountChanged, std::move(fn)); }
    void Off(int handle) const { parlex_detail::Services().accountChanged.erase(handle); }

    // Internal: merge one field into the cached card.
    void Patch(const char* field, const Json& value) const {
        Json card = Card();
        if (!card.IsObject()) card = Json::Object();
        card[field] = value;
        parlex_detail::WriteJson("account.card", card);
        parlex_detail::Fire(parlex_detail::Services().accountChanged);
    }
};
inline const ParlexAccountFacade ParlexAccount{};

inline void ParlexGrantFacade::RunStats(Json args, ParlexCallback done) const {
    ParlexCloud.Run(StatsFunction(), std::move(args), [done](const ParlexResult& r) {
        if (r.Ok) ParlexAccount.Refresh();
        if (done) done(r);
    });
}

inline void ParlexAccountFacade::Refresh(ParlexCallback done) const {
    auto& s = parlex_detail::Services();
    if (s.accountLoading || !Parlex.LoggedIn()) {
        if (done) done(ParlexResult::Failure(Parlex.LoggedIn() ? "Busy" : "NotSignedIn", "The profile is already loading or nobody is signed in"));
        return;
    }
    s.accountLoading = true;
    s.accountLastLoad = parlex_detail::NowUnix();
    Parlex.GetPlayerCard(Parlex.PlayerId(), [done](const ParlexResult& r) {
        parlex_detail::Services().accountLoading = false;
        if (r.Ok) {
            parlex_detail::WriteJson("account.card", r.Data);
            const std::string name = r.GetString("Name");
            if (!name.empty()) parlex_detail::Write("displayName", name);
            parlex_detail::Fire(parlex_detail::Services().accountChanged);
        }
        if (done) done(r);
    });
}

inline void ParlexAccountFacade::SetUsername(const std::string& name, ParlexCallback done) const {
    const std::string problem = CheckUsername(name);
    if (!problem.empty()) {
        if (done) done(ParlexResult::Failure("InvalidParams", problem));
        return;
    }
    Parlex.SetDisplayName(name, [name, done](const ParlexResult& r) {
        if (r.Ok) ParlexAccount.Patch("Name", name);
        if (done) done(r);
    });
}

namespace parlex_detail {
inline void EnsureUsernameTry(const std::string& pattern, int triesLeft, ParlexCallback done) {
    const std::string name = ParlexAccount.MakeUsername(pattern);
    ParlexAccount.SetUsername(name, [pattern, triesLeft, done](const ParlexResult& r) {
        const bool taken = !r.Ok && (r.ErrorName == "NameNotAvailable" || r.Error.find("taken") != std::string::npos);
        if (taken && triesLeft > 1 && pattern.find('#') != std::string::npos) {
            EnsureUsernameTry(pattern, triesLeft - 1, done);
            return;
        }
        if (done) done(r);
    });
}
}  // namespace parlex_detail

inline void ParlexAccountFacade::EnsureUsername(const std::string& pattern, ParlexCallback done) const {
    if (!Parlex.LoggedIn()) {
        if (done) done(ParlexResult::Failure("NotSignedIn", "Sign in first"));
        return;
    }
    auto go = [pattern, done](const ParlexResult& card) {
        if (!card.Ok) { if (done) done(card); return; }
        if (!ParlexAccount.NeedsUsername()) {
            ParlexResult ok;
            ok.Ok = true;
            if (done) done(ok);
            return;
        }
        parlex_detail::EnsureUsernameTry(pattern.empty() ? std::string("Player####") : pattern, 3, done);
    };
    if (Loaded()) {
        ParlexResult ok;
        ok.Ok = true;
        go(ok);
    } else {
        Refresh(go);
    }
}

inline void ParlexAccountFacade::SetDescription(const std::string& text, ParlexCallback done) const {
    const std::string problem = CheckDescription(text);
    if (!problem.empty()) {
        if (done) done(ParlexResult::Failure("InvalidParams", problem));
        return;
    }
    Parlex.SetBio(text, [done](const ParlexResult& r) {
        if (r.Ok) ParlexAccount.Patch("Bio", r.GetString("Bio"));
        if (done) done(r);
    });
}

inline void ParlexAccountFacade::SetPicture(const std::string& url, ParlexCallback done) const {
    if (url.compare(0, 8, "https://") != 0) {
        if (done) done(ParlexResult::Failure("InvalidParams", "The picture must be an https:// Meta or Discord image address."));
        return;
    }
    Parlex.SetAvatarUrl(url, [url, done](const ParlexResult& r) {
        if (r.Ok) ParlexAccount.Refresh();  // the server may keep a Meta/Discord picture instead
        if (done) done(r);
    });
}

inline void ParlexAccountFacade::LoadTexts(const std::string& language, ParlexCallback done) const {
    std::string ask = language;
    if (ask.empty()) ask = Language();
    if (ask.empty()) ask = DeviceLanguage();
    Parlex.GetLocalizedText(ask, [done](const ParlexResult& r) {
        if (r.Ok) {
            parlex_detail::WriteJson("account.texts", r.Get("Texts").IsObject() ? r.Get("Texts") : Json::Object());
            parlex_detail::WriteJson("account.languages", r.Get("Languages").IsArray() ? r.Get("Languages") : Json::Array());
            parlex_detail::Write("account.langDefault", r.GetString("Default"));
            parlex_detail::Write("account.lang", r.GetString("Language"));
            parlex_detail::Fire(parlex_detail::Services().accountChanged);
        }
        if (done) done(r);
    });
}

inline void ParlexAccountFacade::SetLanguage(const std::string& code, ParlexCallback done) const {
    Parlex.SetPlayerLanguage(code, [done](const ParlexResult& r) {
        if (!r.Ok) { if (done) done(r); return; }
        ParlexAccount.LoadTexts(r.GetString("Language"), done);
    });
}

inline void ParlexAccountFacade::SetAppearance(ParlexAppearance a, ParlexCallback done) const {
    const char* code = a == ParlexAppearance::Offline ? "offline" : (a == ParlexAppearance::DoNotDisturb ? "dnd" : "online");
    parlex_detail::Write("account.appearance", code);
    parlex_detail::WriteFile(parlex_detail::DataFile(Parlex.TitleId() + ".appearance"), code);
    parlex_detail::Fire(parlex_detail::Services().accountChanged);
    if (!Parlex.LoggedIn()) {
        if (done) done(ParlexResult::Failure("NotSignedIn", "Saved; it is sent when the player signs in"));
        return;
    }
    Parlex.SetOnlinePrivacy(a == ParlexAppearance::Offline, std::move(done));
}

inline void ParlexAccountFacade::RestoreAppearance(ParlexAppearance fallback, ParlexCallback done) const {
    const std::string saved = parlex_detail::ReadFile(parlex_detail::DataFile(Parlex.TitleId() + ".appearance"));
    ParlexAppearance a = fallback;
    if (saved == "offline") a = ParlexAppearance::Offline;
    else if (saved == "dnd") a = ParlexAppearance::DoNotDisturb;
    else if (saved == "online") a = ParlexAppearance::Online;
    SetAppearance(a, std::move(done));
}

inline void ParlexAccountFacade::RefreshBadges(ParlexCallback done) const {
    auto& s = parlex_detail::Services();
    if (s.badgesLoading) return;
    s.badgesLoading = true;
    Parlex.GetMyBadges([done](const ParlexResult& r) {
        parlex_detail::Services().badgesLoading = false;
        if (r.Ok) {
            parlex_detail::WriteJson("account.badges", r.Get("Badges").IsArray() ? r.Get("Badges") : Json::Array());
            parlex_detail::Fire(parlex_detail::Services().accountChanged);
        }
        if (done) done(r);
    });
}

// ---------------------------------------------------------------------------
// ParlexStanding - is the account in good standing, limited, or banned?
//   Banned:  an active Parlex ban (from sign-in or any call), or a ban item.
//   Limited: muted for everyone by a moderator, silently muted in rooms, or a
//            limit item.
// ---------------------------------------------------------------------------
struct ParlexStandingFacade {
    ParlexStandingLevel Level() const {
        if (ParlexBan.IsBanned() || ParlexModeration.HasBanItem()) return ParlexStandingLevel::Banned;
        if (Muted() || ShadowMuted() || ParlexModeration.HasLimitItem()) return ParlexStandingLevel::Limited;
        return ParlexStandingLevel::Good;
    }
    bool IsBanned() const { return Level() == ParlexStandingLevel::Banned; }
    bool IsLimited() const { return Level() == ParlexStandingLevel::Limited; }
    bool IsGood() const { return Level() == ParlexStandingLevel::Good; }
    static std::string LevelName(ParlexStandingLevel l) {
        switch (l) {
            case ParlexStandingLevel::Banned: return "Banned";
            case ParlexStandingLevel::Limited: return "Limited";
            default: return "Good standing";
        }
    }
    std::string Name() const { return LevelName(Level()); }

    bool Muted() const { return ParlexServerGate.Muted(); }
    std::string MuteReason() const { return ParlexServerGate.Current().MuteReason; }
    std::string MuteEnds() const { return ParlexServerGate.Current().MuteEnds; }
    bool ShadowMuted() const {
        const std::string me = Parlex.PlayerId();
        if (me.empty()) return false;
        for (const auto& id : ParlexServerGate.Current().ShadowMuted) if (id == me) return true;
        return false;
    }

    std::vector<std::string> Reasons() const {
        std::vector<std::string> out;
        if (ParlexBan.IsBanned()) out.push_back(ParlexBan.LengthText() + " (" + ParlexBan.Reason() + "). " + ParlexBan.Describe());
        if (ParlexModeration.HasBanItem()) out.push_back("The account holds the ban item " + ParlexModeration.BanItem() + ".");
        if (Muted()) {
            std::string m = "Muted for everyone";
            if (!MuteReason().empty()) m += ": " + MuteReason();
            double ends = 0.0;
            if (parlex_detail::ParseTime(MuteEnds(), ends)) m += " (ends in " + parlex_detail::Countdown(ends - parlex_detail::NowUnix()) + ")";
            out.push_back(m + ".");
        }
        if (ParlexModeration.HasLimitItem()) out.push_back("The account holds the limit item " + ParlexModeration.LimitItem() + ".");
        return out;  // a silent mute is deliberately not described to the player
    }
    std::string Describe() const {
        const auto reasons = Reasons();
        if (reasons.empty()) return Level() == ParlexStandingLevel::Good ? "Your account is in good standing." : std::string();
        std::string out;
        for (const auto& r : reasons) out += (out.empty() ? "" : " ") + r;
        return out;
    }
    unsigned int Revision() const {
        return parlex_detail::Revision("ban.active") + parlex_detail::Revision("gate.status") + parlex_detail::Revision("wallet.inv");
    }

    // Reads the ban and appeal status without a session (works while banned).
    void CheckAppeal(ParlexCallback done = ParlexCallback()) const {
        Parlex.GetBanAppealStatus([done](const ParlexResult& r) {
            if (r.Ok) {
                parlex_detail::WriteJson("standing.appeal", r.Data);
                if (r.GetBool("Banned") && !ParlexBan.IsBanned()) {
                    ParlexResult ban;
                    ban.BanReason = r.GetString("Reason");
                    ban.BanExpires = r.GetString("Until");
                    ParlexBan.Notify(ban);
                } else if (!r.GetBool("Banned") && ParlexBan.IsBanned() && !Parlex.LoggedIn()) {
                    ParlexBan.Clear();
                }
            }
            if (done) done(r);
        });
    }
    // One appeal open at a time; a week's wait after a denial.
    void Appeal(const std::string& message, ParlexCallback done = ParlexCallback()) const {
        if (message.empty()) {
            if (done) done(ParlexResult::Failure("InvalidParams", "Write what the appeal is about."));
            return;
        }
        Parlex.SubmitBanAppeal(message, [done](const ParlexResult& r) {
            if (r.Ok) parlex_detail::WriteJson("standing.appeal", r.Data);
            if (done) done(r);
        });
    }
    // The last CheckAppeal / Appeal reply: {Banned, Reason, Until, Appeal}.
    Json AppealData() const { return parlex_detail::ReadJson("standing.appeal"); }
    bool HasAppeal() const { return AppealData()["Appeal"].IsObject(); }
};
inline const ParlexStandingFacade ParlexStanding{};

// ---------------------------------------------------------------------------
// ParlexDaily - daily login rewards. The server picks the day (UTC).
// Two sources, same data: Parlex's built-in Daily rewards page (default), or the
// ParlexGetDailyLogin / ParlexClaimDailyLogin handlers in
// Scripts/Parlex/ParlexGrant.cloudscript.js (UseCloudScript(true)).
// ---------------------------------------------------------------------------
struct ParlexDailyFacade {
    void UseCloudScript(bool on) const { parlex_detail::Write("daily.cloud", on ? "1" : ""); }
    bool UsesCloudScript() const { return parlex_detail::Read("daily.cloud") == "1"; }
    void SetCloudFunctions(const std::string& status, const std::string& claim) const {
        parlex_detail::Write("daily.fnStatus", status);
        parlex_detail::Write("daily.fnClaim", claim);
    }

    bool Loaded() const { return !parlex_detail::Read("daily.data").empty(); }
    unsigned int Revision() const { return parlex_detail::Revision("daily.data"); }
    Json Data() const { return parlex_detail::ReadJson("daily.data"); }
    bool Enabled() const { return Data()["Enabled"].AsBool(false); }
    bool CanClaim() const { return Enabled() && Data()["CanClaim"].AsBool(false); }
    int Streak() const { return Data()["Streak"].AsInt(0); }
    int DayIndex() const { return Data()["DayIndex"].AsInt(0); }
    int Cycle() const { return Data()["Cycle"].AsInt(0); }
    std::vector<Json> Rewards() const { return Data()["Rewards"].Items(); }
    // The reward label for a day ("100 GC", "Top Hat"); today when day < 0.
    std::string Label(int day = -1) const {
        const auto list = Rewards();
        const int i = day < 0 ? DayIndex() : day;
        if (i < 0 || i >= static_cast<int>(list.size())) return std::string();
        const Json& o = list[static_cast<size_t>(i)];
        if (!o.IsObject()) return o.AsString();
        std::string l = parlex_detail::Str(o, {"Label", "Name"});
        if (l.empty()) {
            const int amount = parlex_detail::Int(o, {"Amount"}, 0);
            const std::string cur = parlex_detail::Str(o, {"VirtualCurrency", "Currency"});
            l = amount > 0 ? std::to_string(amount) + " " + cur : parlex_detail::Str(o, {"ItemId"});
        }
        return l;
    }
    double SecondsToNext() const {
        const double left = Data()["SecondsToNext"].AsNumber(0.0) - (parlex_detail::NowUnix() -
                            std::strtod(parlex_detail::Read("daily.fetched", "0").c_str(), nullptr));
        return left > 0.0 ? left : 0.0;
    }
    std::string NextText() const { return CanClaim() ? std::string("Ready") : parlex_detail::Countdown(SecondsToNext()); }
    // Bonus days multiply currency rewards (2x-10x); see ParlexEvents.
    std::string LastReward() const { return parlex_detail::Read("daily.last"); }

    void Refresh(ParlexCallback done = ParlexCallback()) const {
        auto& s = parlex_detail::Services();
        if (s.dailyLoading || !Parlex.LoggedIn()) return;
        s.dailyLoading = true;
        s.dailyLastLoad = parlex_detail::NowUnix();
        const bool cloud = UsesCloudScript();
        auto take = [cloud, done](const ParlexResult& r) {
            parlex_detail::Services().dailyLoading = false;
            if (r.Ok) {
                parlex_detail::Write("daily.fetched", Json::FormatNumber(parlex_detail::NowUnix()));
                parlex_detail::WriteJson("daily.data", cloud ? ParlexCloud.Result(r) : r.Data);
            }
            if (done) done(r);
        };
        if (cloud) ParlexCloud.Run(parlex_detail::Read("daily.fnStatus", "ParlexGetDailyLogin"), Json::Object(), take);
        else Parlex.GetDailyReward(take);
    }
    bool Due(float everySeconds) const {
        const auto& s = parlex_detail::Services();
        return Parlex.LoggedIn() && !s.dailyLoading && parlex_detail::NowUnix() - s.dailyLastLoad >= everySeconds;
    }
    // r.GetString("Reward") is what was given (for the Cloud Script source too).
    void Claim(ParlexCallback done = ParlexCallback()) const {
        const bool cloud = UsesCloudScript();
        auto after = [cloud, done](const ParlexResult& r) {
            ParlexResult out = r;
            if (r.Ok && cloud) out.Data = ParlexCloud.Result(r);  // same shape as ClaimDailyReward
            if (out.Ok) {
                parlex_detail::Write("daily.last", out.GetString("Reward"));
                ParlexWallet.Refresh();
                ParlexDailyFacade().Refresh();
            }
            if (done) done(out);
        };
        if (cloud) ParlexCloud.Run(parlex_detail::Read("daily.fnClaim", "ParlexClaimDailyLogin"), Json::Object(), after);
        else Parlex.ClaimDailyReward(after);
    }
};
inline const ParlexDailyFacade ParlexDaily{};

// ---------------------------------------------------------------------------
// ParlexEvents - what the Events and seasons page has scheduled.
// ---------------------------------------------------------------------------
struct ParlexEventsFacade {
    bool Loaded() const { return !parlex_detail::Read("events.data").empty(); }
    unsigned int Revision() const { return parlex_detail::Revision("events.data"); }
    Json Data() const { return parlex_detail::ReadJson("events.data"); }
    // Store-wide sale percent and daily-reward multiplier right now.
    int SalePercent() const { return Data()["SalePercent"].AsInt(0); }
    double BonusMultiplier() const { return Data()["BonusMultiplier"].AsNumber(1.0); }
    std::vector<ParlexEventInfo> Events() const { return Parse(Data()["Events"]); }
    std::vector<ParlexEventInfo> Seasons() const { return Parse(Data()["Seasons"]); }
    std::vector<ParlexEventInfo> LiveEvents() const { return OnlyLive(Events()); }
    bool HasLiveSeason() const { return !OnlyLive(Seasons()).empty(); }
    ParlexEventInfo LiveSeason() const {
        const auto live = OnlyLive(Seasons());
        return live.empty() ? ParlexEventInfo() : live.front();
    }
    // The last finished season: top ten and the player's own place.
    Json Previous() const { return Data()["Previous"]; }
    // "Ends in 3d 4h" / "Starts in 2h 10m" / "".
    static std::string When(const ParlexEventInfo& e) {
        const double now = parlex_detail::NowUnix();
        if (e.Live && e.EndsUnix > now) return "Ends in " + parlex_detail::Countdown(e.EndsUnix - now);
        if (!e.Live && e.StartsUnix > now) return "Starts in " + parlex_detail::Countdown(e.StartsUnix - now);
        return std::string();
    }

    void Refresh(ParlexCallback done = ParlexCallback()) const {
        auto& s = parlex_detail::Services();
        if (s.eventsLoading || !Parlex.LoggedIn()) return;
        s.eventsLoading = true;
        s.eventsLastLoad = parlex_detail::NowUnix();
        Parlex.GetActiveEvents([done](const ParlexResult& r) {
            parlex_detail::Services().eventsLoading = false;
            if (r.Ok && r.Data.Dump() != parlex_detail::Read("events.data")) parlex_detail::WriteJson("events.data", r.Data);
            if (done) done(r);
        });
    }
    bool Due(float everySeconds) const {
        const auto& s = parlex_detail::Services();
        return Parlex.LoggedIn() && !s.eventsLoading && parlex_detail::NowUnix() - s.eventsLastLoad >= everySeconds;
    }

    static std::vector<ParlexEventInfo> Parse(const Json& list) {
        std::vector<ParlexEventInfo> out;
        const double now = parlex_detail::NowUnix();
        for (const Json& o : list.Items()) {
            if (!o.IsObject()) continue;
            ParlexEventInfo e;
            e.Id = parlex_detail::Str(o, {"Id", "EventId", "SeasonId"});
            e.Name = parlex_detail::Str(o, {"Name", "Title"});
            e.Kind = parlex_detail::Str(o, {"Kind", "Type"});
            e.Description = parlex_detail::Str(o, {"Description", "Text", "Message"});
            e.Statistic = parlex_detail::Str(o, {"Statistic", "StatisticName", "Stat"});
            e.Starts = parlex_detail::Str(o, {"Starts", "Start", "From", "StartsAt"});
            e.Ends = parlex_detail::Str(o, {"Ends", "End", "Until", "EndsAt"});
            const bool hasStart = parlex_detail::ParseTime(e.Starts, e.StartsUnix);
            const bool hasEnd = parlex_detail::ParseTime(e.Ends, e.EndsUnix);
            const Json& live = o["Live"].IsBool() ? o["Live"] : o["Active"];
            e.Live = live.IsBool() ? live.AsBool() : ((!hasStart || e.StartsUnix <= now) && (!hasEnd || e.EndsUnix > now));
            e.Raw = o;
            out.push_back(std::move(e));
        }
        return out;
    }

private:
    static std::vector<ParlexEventInfo> OnlyLive(std::vector<ParlexEventInfo> v) {
        v.erase(std::remove_if(v.begin(), v.end(), [](const ParlexEventInfo& e) { return !e.Live; }), v.end());
        return v;
    }
};
inline const ParlexEventsFacade ParlexEvents{};

// ---------------------------------------------------------------------------
// ParlexMessages - messages from the dashboard, rules and gifts. The newest one
// is the "latest announcement" for games that post news as player messages.
// ---------------------------------------------------------------------------
struct ParlexMessagesFacade {
    bool Loaded() const { return !parlex_detail::Read("messages.data").empty(); }
    unsigned int Revision() const { return parlex_detail::Revision("messages.data"); }
    // Newest first.
    std::vector<ParlexMessage> All() const {
        std::vector<ParlexMessage> out;
        const Json list = parlex_detail::ReadJson("messages.data");
        for (const Json& o : list.Items()) {
            ParlexMessage m;
            m.Id = parlex_detail::Int(o, {"MessageId", "Id"}, 0);
            m.Title = parlex_detail::Str(o, {"Title", "Subject"});
            m.Body = parlex_detail::Str(o, {"Body", "Text", "Message"});
            m.Sent = parlex_detail::Str(o, {"Sent", "Timestamp", "Created"});
            m.From = parlex_detail::Str(o, {"From", "Sender"});
            m.Read = o["Read"].AsBool(false) || o["IsRead"].AsBool(false);
            parlex_detail::ParseTime(m.Sent, m.SentUnix);
            out.push_back(std::move(m));
        }
        std::stable_sort(out.begin(), out.end(), [](const ParlexMessage& a, const ParlexMessage& b) {
            return a.SentUnix != b.SentUnix ? a.SentUnix > b.SentUnix : a.Id > b.Id;
        });
        return out;
    }
    bool HasLatest() const { return !All().empty(); }
    ParlexMessage Latest() const {
        const auto all = All();
        return all.empty() ? ParlexMessage() : all.front();
    }
    int UnreadCount() const {
        int n = 0;
        for (const auto& m : All()) if (!m.Read) ++n;
        return n;
    }

    // The text to show as the announcement: the console's live announcement when
    // there is one and `preferServer`, otherwise the latest message.
    std::string AnnouncementText(bool preferServer = true) const {
        if (preferServer && ParlexAnnouncements.Active()) return ParlexAnnouncements.Text();
        return HasLatest() ? Latest().Text() : (ParlexAnnouncements.Active() ? ParlexAnnouncements.Text() : std::string());
    }
    // True when the latest message has not been marked seen on this machine.
    bool LatestIsNew() const {
        if (!HasLatest()) return false;
        return parlex_detail::ReadFile(SeenFile()) != std::to_string(Latest().Id);
    }
    void MarkLatestSeen() const {
        if (HasLatest()) parlex_detail::WriteFile(SeenFile(), std::to_string(Latest().Id));
    }
    std::string SeenFile() const { return parlex_detail::DataFile(Parlex.TitleId() + ".message"); }

    void Refresh(ParlexCallback done = ParlexCallback()) const {
        auto& s = parlex_detail::Services();
        if (s.messagesLoading || !Parlex.LoggedIn()) return;
        s.messagesLoading = true;
        s.messagesLastLoad = parlex_detail::NowUnix();
        Parlex.GetMessages([done](const ParlexResult& r) {
            parlex_detail::Services().messagesLoading = false;
            if (r.Ok) {
                const Json& list = r.Get("Messages");
                const std::string next = (list.IsArray() ? list : Json::Array()).Dump();
                if (next != parlex_detail::Read("messages.data")) parlex_detail::Write("messages.data", next);
            }
            if (done) done(r);
        });
    }
    bool Due(float everySeconds) const {
        const auto& s = parlex_detail::Services();
        return Parlex.LoggedIn() && !s.messagesLoading && parlex_detail::NowUnix() - s.messagesLastLoad >= everySeconds;
    }
    void MarkRead(int messageId, ParlexCallback done = ParlexCallback()) const {
        Parlex.MarkMessageRead(messageId, [done](const ParlexResult& r) {
            if (r.Ok) ParlexMessagesFacade().Refresh();
            if (done) done(r);
        });
    }
};
inline const ParlexMessagesFacade ParlexMessages{};

// ---------------------------------------------------------------------------
// ParlexParty - friends grouping up. The leader picks the room; with AutoFollow on
// the others join that Photon room (Net.JoinOrCreateRoom) when it changes. Use
// ParlexParty.JoinRoom(name) to join rooms so the party knows where you are.
// Turn parties on for the game on the dashboard's Friends and parties page.
// ---------------------------------------------------------------------------
struct ParlexPartyFacade {
    unsigned int Revision() const { return parlex_detail::Revision("party.data") + parlex_detail::Revision("party.invites"); }
    Json Data() const { return parlex_detail::ReadJson("party.data"); }
    bool InParty() const { return Data().IsObject(); }
    std::string Id() const { return Data()["Id"].AsString(); }
    std::string LeaderId() const { return Data()["Leader"].AsString(); }
    bool IsLeader() const { return InParty() && LeaderId() == Parlex.PlayerId(); }
    std::string Room() const { return Data()["Room"].AsString(); }
    std::string ServerId() const { return Data()["ServerId"].AsString(); }
    std::string Area() const { return Data()["Area"].AsString(); }
    int Max() const { return Data()["Max"].AsInt(0); }
    std::vector<ParlexPartyMember> Members() const {
        std::vector<ParlexPartyMember> out;
        const Json party = Data();
        for (const Json& o : party["Members"].Items()) {
            ParlexPartyMember m;
            m.Id = o["PlayFabId"].AsString();
            m.Name = o["Name"].AsString();
            m.Room = o["Room"].AsString();
            m.Leader = o["Leader"].AsBool(false);
            m.Online = o["Online"].AsBool(false);
            out.push_back(std::move(m));
        }
        return out;
    }
    // Waiting invites as (party id, from name).
    std::vector<std::pair<std::string, std::string>> Invites() const {
        std::vector<std::pair<std::string, std::string>> out;
        const Json invites = parlex_detail::ReadJson("party.invites");
        for (const Json& o : invites.Items()) {
            const std::string id = o["PartyId"].AsString();
            if (!id.empty()) out.emplace_back(id, o["FromName"].AsString());
        }
        return out;
    }

    bool AutoFollow() const { return parlex_detail::Read("party.autoFollow", "1") == "1"; }
    void SetAutoFollow(bool on) const { parlex_detail::Write("party.autoFollow", on ? "1" : "0"); }

    void Refresh(ParlexCallback done = ParlexCallback()) const;
    bool Due(float everySeconds) const {
        const auto& s = parlex_detail::Services();
        return Parlex.LoggedIn() && !s.partyLoading && parlex_detail::NowUnix() - s.partyLastLoad >= everySeconds;
    }
    void Create(ParlexCallback done = ParlexCallback()) const;
    void Invite(const std::string& playerId, ParlexCallback done = ParlexCallback()) const;
    void Accept(const std::string& partyId, ParlexCallback done = ParlexCallback()) const;
    void Decline(const std::string& partyId, ParlexCallback done = ParlexCallback()) const;
    void Leave(ParlexCallback done = ParlexCallback()) const;
    void Kick(const std::string& playerId, ParlexCallback done = ParlexCallback()) const;
    // Leader only: where the party goes. Members with AutoFollow join it.
    void SetRoom(const std::string& room, const std::string& serverId = std::string(), const std::string& area = std::string(),
                 ParlexCallback done = ParlexCallback()) const;

    // Photon rooms. JoinRoom joins (or creates) the room, remembers it, tells Parlex
    // the player is there and, for the leader, moves the party to it.
    // When Photon is not connected yet it connects and joins once it can (Pump).
    bool JoinRoom(const std::string& room, int maxPlayers = 0) const;
    // Finishes a queued JoinRoom. ParlexManager calls it every frame.
    void Pump() const;
    bool JoinPending() const { return !parlex_detail::Read("net.pendingRoom").empty(); }
    // For lobby code that joins rooms itself (Net.JoinOrCreateRoom): tell the party
    // which room that was, so a leader's party follows and friends can join.
    void TrackRoom(const std::string& room) const {
        parlex_detail::Write("net.room", room);
        if (room.empty() || !Parlex.LoggedIn()) return;
        const ParlexServerInfo* photon = ParlexServerGate.Current().FindKind("photon");
        Parlex.ServerPresence(photon ? photon->Id : std::string(), room, ParlexCallback());
        if (IsLeader() && Room() != room) SetRoom(room);
    }
    // The room joined through JoinRoom / TrackRoom while still in it ("" otherwise).
    std::string CurrentRoom() const { return Net.InRoom ? parlex_detail::Read("net.room") : std::string(); }
    void LeaveRoom() const {
        parlex_detail::Write("net.room", "");
        Net.LeaveRoom();
        if (Parlex.LoggedIn()) Parlex.LeaveServer(ParlexCallback());
    }

    int OnChanged(std::function<void()> fn) const { return parlex_detail::AddListener(parlex_detail::Services().partyChanged, std::move(fn)); }
    int OnInviteArrived(std::function<void(const std::string& partyId, const std::string& fromName)> fn) const {
        return parlex_detail::AddListener(parlex_detail::Services().partyInvite, std::move(fn));
    }
    int OnLeaderRoomChanged(std::function<void(const std::string& room)> fn) const {
        return parlex_detail::AddListener(parlex_detail::Services().partyLeaderRoom, std::move(fn));
    }
    void Off(int handle) const {
        auto& s = parlex_detail::Services();
        s.partyChanged.erase(handle);
        s.partyInvite.erase(handle);
        s.partyLeaderRoom.erase(handle);
    }

    // Internal: take a reply carrying "Party".
    void Read(const ParlexResult& r) const {
        const Json& p = r.Get("Party");
        const std::string before = Room();
        if (!p.IsObject()) {
            parlex_detail::Write("party.data", "");
            parlex_detail::Write("party.followed", "");
            return;
        }
        parlex_detail::WriteJson("party.data", p);
        const std::string room = p["Room"].AsString();
        if (room == before || room.empty() || IsLeader()) return;
        parlex_detail::Fire(parlex_detail::Services().partyLeaderRoom, room);
        if (AutoFollow() && parlex_detail::Read("party.followed") != room && CurrentRoom() != room) {
            parlex_detail::Write("party.followed", room);
            JoinRoom(room);
        }
    }
};
inline const ParlexPartyFacade ParlexParty{};

inline void ParlexPartyFacade::Refresh(ParlexCallback done) const {
    auto& s = parlex_detail::Services();
    if (s.partyLoading || !Parlex.LoggedIn()) return;
    s.partyLoading = true;
    s.partyLastLoad = parlex_detail::NowUnix();
    Parlex.GetMyParty([done](const ParlexResult& r) {
        if (r.Ok) ParlexParty.Read(r);
        Parlex.GetPartyInvites([r, done](const ParlexResult& q) {
            auto& s1 = parlex_detail::Services();
            s1.partyLoading = false;
            if (q.Ok) {
                const Json& list = q.Get("Invites");
                parlex_detail::WriteJson("party.invites", list.IsArray() ? list : Json::Array());
                for (const auto& inv : ParlexParty.Invites()) {
                    if (s1.seenInvites.insert(inv.first).second) {
                        parlex_detail::Fire(s1.partyInvite, inv.first, inv.second);
                        ParlexNotify.Push("Party invite", (inv.second.empty() ? std::string("A friend") : inv.second) +
                                          " invited you to their party.", "friend");
                    }
                }
            }
            parlex_detail::Fire(s1.partyChanged);
            if (done) done(r.Ok ? q : r);
        });
    });
}

namespace parlex_detail {
inline ParlexCallback PartyAfter(ParlexCallback done, bool read) {
    return [done, read](const ParlexResult& r) {
        if (r.Ok && read) ParlexParty.Read(r);
        Fire(Services().partyChanged);
        if (done) done(r);
    };
}
}  // namespace parlex_detail

inline void ParlexPartyFacade::Create(ParlexCallback done) const {
    Parlex.CreateParty([done](const ParlexResult& r) {
        // A party made while in a room starts there.
        if (r.Ok) {
            ParlexParty.Read(r);
            const std::string room = ParlexParty.CurrentRoom();
            if (!room.empty() && ParlexParty.Room().empty()) ParlexParty.SetRoom(room);
        }
        parlex_detail::Fire(parlex_detail::Services().partyChanged);
        if (done) done(r);
    });
}
inline void ParlexPartyFacade::Invite(const std::string& playerId, ParlexCallback done) const {
    if (playerId.empty()) { if (done) done(ParlexResult::Failure("InvalidParams", "Which player?")); return; }
    auto send = [playerId, done]() {
        Parlex.InviteToParty(playerId, [done](const ParlexResult& r) {
            if (r.Ok) ParlexParty.Refresh();
            if (done) done(r);
        });
    };
    if (InParty()) { send(); return; }
    // Inviting without a party makes one first, like pressing Party on a friend.
    Create([send, done](const ParlexResult& r) { if (r.Ok) send(); else if (done) done(r); });
}
inline void ParlexPartyFacade::Accept(const std::string& partyId, ParlexCallback done) const {
    Parlex.AcceptPartyInvite(partyId, [partyId, done](const ParlexResult& r) {
        if (r.Ok) {
            Json keep = Json::Array();
            const Json invites = parlex_detail::ReadJson("party.invites");
            for (const Json& o : invites.Items()) if (o["PartyId"].AsString() != partyId) keep.Push(o);
            parlex_detail::WriteJson("party.invites", keep);
        }
        parlex_detail::PartyAfter(done, true)(r);
    });
}
inline void ParlexPartyFacade::Decline(const std::string& partyId, ParlexCallback done) const {
    Json keep = Json::Array();
    const Json invites = parlex_detail::ReadJson("party.invites");
    for (const Json& o : invites.Items()) if (o["PartyId"].AsString() != partyId) keep.Push(o);
    parlex_detail::WriteJson("party.invites", keep);
    parlex_detail::Fire(parlex_detail::Services().partyChanged);
    Parlex.DeclinePartyInvite(partyId, std::move(done));
}
inline void ParlexPartyFacade::Leave(ParlexCallback done) const {
    Parlex.LeaveParty([done](const ParlexResult& r) {
        parlex_detail::Write("party.data", "");
        parlex_detail::Write("party.followed", "");
        parlex_detail::Fire(parlex_detail::Services().partyChanged);
        if (done) done(r);
    });
}
inline void ParlexPartyFacade::Kick(const std::string& playerId, ParlexCallback done) const {
    Parlex.KickFromParty(playerId, parlex_detail::PartyAfter(std::move(done), true));
}
inline void ParlexPartyFacade::SetRoom(const std::string& room, const std::string& serverId, const std::string& area,
                                       ParlexCallback done) const {
    if (!IsLeader()) {
        if (done) done(ParlexResult::Failure("NotAllowed", "Only the party leader can set the room"));
        return;
    }
    parlex_detail::Write("party.followed", room);
    Parlex.SetPartyRoom(room, serverId, area, parlex_detail::PartyAfter(std::move(done), true));
}
inline bool ParlexPartyFacade::JoinRoom(const std::string& room, int maxPlayers) const {
    if (room.empty()) return false;
    const NetState state = Net.State.Value();
    const bool ready = state == NetState::ConnectedToMaster || state == NetState::InLobby || state == NetState::InRoom;
    if (!ready) {
        // Not on the master server yet: connect and let Pump() join once it is.
        parlex_detail::Write("net.pendingRoom", room);
        parlex_detail::Write("net.pendingMax", std::to_string(maxPlayers));
        if (state == NetState::Disconnected || state == NetState::Failed) Net.Connect();
        return true;
    }
    if (state == NetState::InRoom) {
        if (CurrentRoom() == room) return true;
        // Photon goes back through the master server between rooms; Pump finishes it.
        Net.LeaveRoom();
        parlex_detail::Write("net.pendingRoom", room);
        parlex_detail::Write("net.pendingMax", std::to_string(maxPlayers));
        return true;
    }
    if (!Net.JoinOrCreateRoom(room, maxPlayers)) return false;
    parlex_detail::Write("net.pendingRoom", "");
    TrackRoom(room);
    return true;
}
inline void ParlexPartyFacade::Pump() const {
    const std::string room = parlex_detail::Read("net.pendingRoom");
    if (room.empty()) return;
    const NetState state = Net.State.Value();
    if (state != NetState::ConnectedToMaster && state != NetState::InLobby) return;
    const int maxPlayers = std::atoi(parlex_detail::Read("net.pendingMax", "0").c_str());
    parlex_detail::Write("net.pendingRoom", "");
    if (Net.JoinOrCreateRoom(room, maxPlayers)) TrackRoom(room);
}

// Friends: join a friend's room (declared in ParlexScriptApi.h).
inline void ParlexFriendsFacade::Join(const std::string& id, ParlexCallback done) const {
    if (id.empty() || !Parlex.LoggedIn()) return;
    Parlex.JoinFriend(id, [done](const ParlexResult& r) {
        if (r.Ok && !r.GetString("Room").empty()) ParlexParty.JoinRoom(r.GetString("Room"));
        if (done) done(r);
    });
}

// ---------------------------------------------------------------------------
// ParlexServerApi - /Server/ calls with a secret key, for dedicated servers, bots
// and tools. NEVER ship a key in a game build: anything in a build can be read.
// The key comes from SetKey, else -parlexKey <key> / PARLEX_KEY like the agent.
// ---------------------------------------------------------------------------
struct ParlexServerApiFacade {
    void SetKey(const std::string& key) const { parlex_detail::Services().serverKey = key; }
    std::string Key() const {
        const std::string& k = parlex_detail::Services().serverKey;
        return k.empty() ? ParlexServerAgent.FindKey() : k;
    }
    bool HasKey() const { return !Key().empty(); }

    void Call(const std::string& api, Json body, ParlexCallback done) const {
        const std::string key = Key();
        if (key.empty()) {
            if (done) done(ParlexResult::Failure("NoServerKey", "Server calls need a secret key (-parlexKey <key>, PARLEX_KEY or ParlexServerApi.SetKey)."));
            return;
        }
        if (!body.IsObject()) body = Json::Object();
        Parlex.Send("/Server/" + api, body, false, std::move(done), HttpHeaders{{"X-Parlex-Key", key}});
    }

    void GrantItemsToUser(const std::string& playerId, const std::vector<std::string>& itemIds, const std::string& catalog,
                          ParlexCallback done = ParlexCallback()) const {
        Json body = Json::Map({{"PlayFabId", playerId}, {"ItemIds", Json(itemIds)}});
        if (!catalog.empty()) body["CatalogVersion"] = catalog;
        Call("GrantItemsToUser", body, std::move(done));
    }
    void RevokeInventoryItem(const std::string& playerId, const std::string& itemInstanceId, ParlexCallback done = ParlexCallback()) const {
        Call("RevokeInventoryItem", Json::Map({{"PlayFabId", playerId}, {"ItemInstanceId", itemInstanceId}}), std::move(done));
    }
    void AddUserVirtualCurrency(const std::string& playerId, const std::string& currency, int amount, ParlexCallback done = ParlexCallback()) const {
        Call("AddUserVirtualCurrency", Json::Map({{"PlayFabId", playerId}, {"VirtualCurrency", currency}, {"Amount", amount}}), std::move(done));
    }
    void SubtractUserVirtualCurrency(const std::string& playerId, const std::string& currency, int amount, ParlexCallback done = ParlexCallback()) const {
        Call("SubtractUserVirtualCurrency", Json::Map({{"PlayFabId", playerId}, {"VirtualCurrency", currency}, {"Amount", amount}}), std::move(done));
    }
    // values: {"wins": 3, "level": 7}
    void UpdatePlayerStatistics(const std::string& playerId, const Json& values, ParlexCallback done = ParlexCallback()) const {
        Json list = Json::Array();
        for (size_t i = 0; i < values.Keys().size(); ++i) list.Push(Json::Map({{"StatisticName", values.Keys()[i]}, {"Value", values.Values()[i]}}));
        Call("UpdatePlayerStatistics", Json::Map({{"PlayFabId", playerId}, {"Statistics", list}}), std::move(done));
    }
    void GetPlayerStatistics(const std::string& playerId, const std::vector<std::string>& names, ParlexCallback done) const {
        Json body = Json::Map({{"PlayFabId", playerId}});
        if (!names.empty()) body["StatisticNames"] = Json(names);
        Call("GetPlayerStatistics", body, std::move(done));
    }
    void GetUserInventory(const std::string& playerId, ParlexCallback done) const { Call("GetUserInventory", Json::Map({{"PlayFabId", playerId}}), std::move(done)); }
    void GetUserData(const std::string& playerId, ParlexCallback done) const { Call("GetUserData", Json::Map({{"PlayFabId", playerId}}), std::move(done)); }
    void UpdateUserData(const std::string& playerId, const Json& data, ParlexCallback done = ParlexCallback()) const {
        Call("UpdateUserData", Json::Map({{"PlayFabId", playerId}, {"Data", data}}), std::move(done));
    }
    // hours <= 0 bans for good.
    void BanUser(const std::string& playerId, const std::string& reason, int hours, ParlexCallback done = ParlexCallback()) const {
        Json ban = Json::Map({{"PlayFabId", playerId}, {"Reason", reason}});
        if (hours > 0) ban["DurationInHours"] = hours;
        Call("BanUsers", Json::Map({{"Bans", Json::List({ban})}}), std::move(done));
    }
    void RevokeAllBansForUser(const std::string& playerId, ParlexCallback done = ParlexCallback()) const {
        Call("RevokeAllBansForUser", Json::Map({{"PlayFabId", playerId}}), std::move(done));
    }
    void GetPlayerProfileFull(const std::string& playerId, ParlexCallback done) const {
        Call("GetPlayerProfileFull", Json::Map({{"PlayFabId", playerId}}), std::move(done));
    }
    // Runs a Cloud Script handler as `playerId`.
    void ExecuteCloudScript(const std::string& playerId, const std::string& function, const Json& args, ParlexCallback done) const {
        Call("ExecuteCloudScript", Json::Map({{"PlayFabId", playerId}, {"FunctionName", function}, {"FunctionParameter", args}}), std::move(done));
    }
};
inline const ParlexServerApiFacade ParlexServerApi{};


// ---------------------------------------------------------------------------
// ParlexPlayers - find players by display name and resolve ids to names. Needs the
// "ParlexFindPlayer" handler from Scripts/Parlex/ParlexSocial.cloudscript.js.
// Shared values: players.hits (JSON array), players.names (id -> name, "" = no name),
// players.pending (ids with a card request in flight).
// ---------------------------------------------------------------------------
struct ParlexPlayerHit {
    std::string Id;
    std::string Name;
    bool HasName = false;
    bool Online = false;
};

struct ParlexPlayersFacade {
    void Find(const std::string& query, ParlexCallback done = ParlexCallback()) const {
        auto& s = parlex_detail::Services();
        if (!Parlex.LoggedIn() || s.playersSearching) {
            if (done) done(ParlexResult::Failure(Parlex.LoggedIn() ? "Busy" : "NotSignedIn", Parlex.LoggedIn() ? "A search is already running" : "Sign in first"));
            return;
        }
        s.playersSearching = true;
        ParlexCloud.Run("ParlexFindPlayer", Json::Map({{"Query", query}}), [done](const ParlexResult& r) {
            parlex_detail::Services().playersSearching = false;
            ParlexResult out = r;
            if (r.Ok) {
                Json hits = Json::Array();
                Json names = parlex_detail::ReadJson("players.names");
                if (!names.IsObject()) names = Json::Object();
                for (const Json& o : ParlexCloudFacade::Result(r)["Players"].Items()) {
                    const std::string id = parlex_detail::Str(o, {"PlayFabId", "Id"});
                    if (id.empty()) continue;
                    const std::string name = parlex_detail::Str(o, {"DisplayName", "Name"});
                    hits.Push(Json::Map({{"Id", id}, {"Name", name}, {"HasName", !name.empty()}, {"Online", o["Online"].AsBool(false)}}));
                    if (!name.empty()) names[id] = name;
                }
                parlex_detail::WriteJson("players.names", names);
                parlex_detail::WriteJson("players.hits", hits);  // bumps the revision
            } else {
                out.Error = r.Error.empty() ? "Search failed" : r.Error;
            }
            if (done) done(out);
        });
    }
    // Hits of the most recent completed Find (empty after a failed one).
    std::vector<ParlexPlayerHit> LastResults() const {
        std::vector<ParlexPlayerHit> out;
        for (const Json& o : parlex_detail::ReadJson("players.hits").Items()) {
            ParlexPlayerHit h;
            h.Id = o["Id"].AsString();
            h.Name = o["Name"].AsString();
            h.HasName = o["HasName"].AsBool(false);
            h.Online = o["Online"].AsBool(false);
            if (!h.Id.empty()) out.push_back(std::move(h));
        }
        return out;
    }
    unsigned int ResultsRevision() const { return parlex_detail::Revision("players.hits"); }
    bool Searching() const { return parlex_detail::Services().playersSearching; }

    // Fetches the player's card once (deduped) and caches the display name.
    void Resolve(const std::string& id) const {
        if (id.empty() || !Parlex.LoggedIn() || Resolved(id)) return;
        Json pending = parlex_detail::ReadJson("players.pending");
        if (!pending.IsObject()) pending = Json::Object();
        if (!pending[id].IsNull()) return;
        pending[id] = true;
        parlex_detail::WriteJson("players.pending", pending);
        Parlex.GetPlayerCard(id, [id](const ParlexResult& r) {
            Json pend = parlex_detail::ReadJson("players.pending");
            if (pend.IsObject()) { pend[id] = Json(); parlex_detail::WriteJson("players.pending", pend); }
            if (!r.Ok) return;  // left unresolved; a later Resolve retries
            Json names = parlex_detail::ReadJson("players.names");
            if (!names.IsObject()) names = Json::Object();
            names[id] = r.GetString("Name");
            parlex_detail::WriteJson("players.names", names);
        });
    }
    std::string CachedName(const std::string& id) const {
        const Json names = parlex_detail::ReadJson("players.names");
        return names.IsObject() ? names[id].AsString() : std::string();
    }
    bool Resolved(const std::string& id) const {
        const Json names = parlex_detail::ReadJson("players.names");
        return names.IsObject() && !names[id].IsNull();
    }
    std::string DisplayFor(const std::string& id, const std::string& fallback = std::string()) const {
        const std::string n = CachedName(id);
        if (!n.empty()) return n;
        if (!fallback.empty()) return fallback;
        return "Player" + (id.size() > 4 ? id.substr(id.size() - 4) : id);
    }
    unsigned int NamesRevision() const { return parlex_detail::Revision("players.names"); }
};
inline const ParlexPlayersFacade ParlexPlayers{};

// ---------------------------------------------------------------------------
// ParlexChat - direct messages between friends, stored by the "ParlexSendChat" /
// "ParlexGetChats" / "ParlexGetChat" / "ParlexMarkChatRead" Cloud Script handlers
// (Scripts/Parlex/ParlexSocial.cloudscript.js). Times are unix seconds.
// Shared values: chat.index (conversation array), chat.thread.<id> (message array).
// Send appends the message locally at once; if the server refuses it the message is
// removed again and the callback gets Ok=false with the reason.
// ---------------------------------------------------------------------------
struct ParlexChatConversation {
    std::string With, Name, Last;
    long long LastTime = 0;
    int Unread = 0;
};
struct ParlexChatMessage {
    std::string From, Text;
    long long Time = 0;
    bool Mine = false;
};

struct ParlexChatFacade {
    static constexpr int MaxLength = 200;

    void Send(const std::string& to, const std::string& text, ParlexCallback done = ParlexCallback()) const {
        const std::string body = parlex_detail::Trim(text);
        if (!Parlex.LoggedIn()) { if (done) done(ParlexResult::Failure("NotSignedIn", "Sign in first")); return; }
        if (to.empty()) { if (done) done(ParlexResult::Failure("BadRequest", "Pick a friend to message")); return; }
        if (body.empty()) { if (done) done(ParlexResult::Failure("BadRequest", "Type a message first")); return; }
        if (static_cast<int>(body.size()) > MaxLength) {
            if (done) done(ParlexResult::Failure("BadRequest", "Messages are at most " + std::to_string(MaxLength) + " characters"));
            return;
        }
        const long long now = static_cast<long long>(parlex_detail::NowUnix());
        const std::string me = Parlex.PlayerId();
        AppendLocal(to, me, body, now);
        const std::string key = "chat.thread." + to;
        ParlexCloud.Run("ParlexSendChat", Json::Map({{"To", to}, {"Text", body}}), [to, body, now, me, key, done](const ParlexResult& r) {
            if (!r.Ok) {
                // Drop the optimistic copy (newest matching message of mine).
                Json list = parlex_detail::ReadJson(key.c_str());
                if (list.IsArray()) {
                    Json kept = Json::Array();
                    std::vector<Json> items = list.Items();
                    for (int i = static_cast<int>(items.size()) - 1; i >= 0; --i) {
                        if (items[i]["From"].AsString() == me && items[i]["Text"].AsString() == body && items[i]["Time"].AsInt(0) == static_cast<int>(now)) {
                            items.erase(items.begin() + i);
                            break;
                        }
                    }
                    for (const Json& j : items) kept.Push(j);
                    parlex_detail::WriteJson(key.c_str(), kept);
                }
            } else {
                // Bump the inbox preview for this friend.
                Json idx = parlex_detail::ReadJson("chat.index");
                Json next = Json::Array();
                bool found = false;
                if (idx.IsArray()) for (const Json& o : idx.Items()) {
                    if (o["With"].AsString() == to) {
                        Json c = o; c["Last"] = body; c["LastTime"] = static_cast<long long>(now); next.Push(c); found = true;
                    } else next.Push(o);
                }
                if (!found) next.Push(Json::Map({{"With", to}, {"Name", ParlexPlayers.CachedName(to)}, {"Last", body}, {"LastTime", static_cast<long long>(now)}, {"Unread", 0}}));
                parlex_detail::WriteJson("chat.index", next);
            }
            if (done) done(r);
        });
    }

    void RefreshInbox(ParlexCallback done = ParlexCallback()) const {
        auto& s = parlex_detail::Services();
        if (!Parlex.LoggedIn() || s.chatLoading) { if (done) done(ParlexResult::Failure(Parlex.LoggedIn() ? "Busy" : "NotSignedIn", "Chat is already loading or nobody is signed in")); return; }
        s.chatLoading = true;
        s.chatLastLoad = parlex_detail::NowUnix();
        ParlexCloud.Run("ParlexGetChats", Json::Object(), [done](const ParlexResult& r) {
            parlex_detail::Services().chatLoading = false;
            if (r.Ok) {
                const Json& list = ParlexCloudFacade::Result(r)["Conversations"];
                const std::string next = (list.IsArray() ? list : Json::Array()).Dump();
                if (next != parlex_detail::Read("chat.index")) parlex_detail::Write("chat.index", next);
            }
            if (done) done(r);
        });
    }
    void Load(const std::string& with, ParlexCallback done = ParlexCallback()) const {
        if (!Parlex.LoggedIn() || with.empty()) { if (done) done(ParlexResult::Failure("BadRequest", "Not signed in or no friend picked")); return; }
        ParlexCloud.Run("ParlexGetChat", Json::Map({{"With", with}}), [with, done](const ParlexResult& r) {
            if (r.Ok) {
                const Json& list = ParlexCloudFacade::Result(r)["Messages"];
                const std::string key = "chat.thread." + with;
                const std::string next = (list.IsArray() ? list : Json::Array()).Dump();
                if (next != parlex_detail::Read(key.c_str())) parlex_detail::Write(key.c_str(), next);
            }
            if (done) done(r);
        });
    }
    void MarkRead(const std::string& with, ParlexCallback done = ParlexCallback()) const {
        // Clear the badge locally first so the UI settles at once.
        Json idx = parlex_detail::ReadJson("chat.index");
        if (idx.IsArray()) {
            Json next = Json::Array();
            bool changed = false;
            for (const Json& o : idx.Items()) {
                if (o["With"].AsString() == with && o["Unread"].AsInt(0) != 0) { Json c = o; c["Unread"] = 0; next.Push(c); changed = true; }
                else next.Push(o);
            }
            if (changed) parlex_detail::WriteJson("chat.index", next);
        }
        ParlexCloud.Run("ParlexMarkChatRead", Json::Map({{"With", with}}), [done](const ParlexResult& r) { if (done) done(r); });
    }

    // Newest conversation first (the server sorts; local sends keep that order loosely).
    std::vector<ParlexChatConversation> Conversations() const {
        std::vector<ParlexChatConversation> out;
        for (const Json& o : parlex_detail::ReadJson("chat.index").Items()) {
            ParlexChatConversation c;
            c.With = o["With"].AsString();
            if (c.With.empty()) continue;
            c.Name = o["Name"].AsString();
            c.Last = o["Last"].AsString();
            c.LastTime = static_cast<long long>(o["LastTime"].AsNumber(0.0));
            c.Unread = o["Unread"].AsInt(0);
            out.push_back(std::move(c));
        }
        return out;
    }
    // Oldest first.
    std::vector<ParlexChatMessage> Messages(const std::string& with) const {
        std::vector<ParlexChatMessage> out;
        const std::string key = "chat.thread." + with;
        const std::string me = Parlex.PlayerId();
        for (const Json& o : parlex_detail::ReadJson(key.c_str()).Items()) {
            ParlexChatMessage m;
            m.From = o["From"].AsString();
            m.Text = o["Text"].AsString();
            m.Time = static_cast<long long>(o["Time"].AsNumber(0.0));
            m.Mine = !me.empty() && m.From == me;
            out.push_back(std::move(m));
        }
        return out;
    }
    int UnreadTotal() const {
        int n = 0;
        for (const auto& c : Conversations()) n += c.Unread;
        return n;
    }
    unsigned int Revision() const { return parlex_detail::Revision("chat.index"); }
    unsigned int ThreadRevision(const std::string& with) const { return parlex_detail::Revision(("chat.thread." + with).c_str()); }
    bool Due(float everySeconds) const {
        const auto& s = parlex_detail::Services();
        return Parlex.LoggedIn() && !s.chatLoading && parlex_detail::NowUnix() - s.chatLastLoad >= everySeconds;
    }
    bool Busy() const { return parlex_detail::Services().chatLoading; }

private:
    void AppendLocal(const std::string& with, const std::string& from, const std::string& text, long long time) const {
        const std::string key = "chat.thread." + with;
        Json list = parlex_detail::ReadJson(key.c_str());
        if (!list.IsArray()) list = Json::Array();
        list.Push(Json::Map({{"From", from}, {"Text", text}, {"Time", time}}));
        std::vector<Json> items = list.Items();
        while (items.size() > 50) items.erase(items.begin());
        Json out = Json::Array();
        for (const Json& j : items) out.Push(j);
        parlex_detail::WriteJson(key.c_str(), out);
    }
};
inline const ParlexChatFacade ParlexChat{};

}  // namespace ModuCPP
