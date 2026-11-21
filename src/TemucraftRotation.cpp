/*
 * This program is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License as published by the
 * Free Software Foundation; either version 2 of the License, or (at your
 * option) any later version.
 */

// mod-temucraft-rotation: facts the 3.3.5 client doesn't give its addons, sent to the Hekili (Temucraft) priority
// helper so its suggestions work more like they do on newer clients.
//
// The addon asks with an addon message to itself ("HKR", "HI"); from then on the server sends, while the player is
// in combat (and now and then outside it):
//   S~<melee haste %>~<ranged haste %>~<spell haste %>~<range>:<enemies>,<range>:<enemies>,...
//       haste with every buff and debuff counted (3.3.5 addons only see haste rating), and the number of enemies
//       fighting you or your group within each range (3.3.5 nameplates only know their creature while it is your
//       target, focus or mouseover, so addons can't count a pack).
//   T~<guid>:<seconds>,<guid>:<seconds>,...
//       time to die of the nearby enemies in combat (target first), from their health over the last seconds. The
//       guid is written like the client's UnitGUID ("0xF130..."). Enemies whose health isn't falling are left out.
// "BY" stops the messages. They are only sent to players whose addon asked for them.

#include "Cell.h"
#include "CellImpl.h"
#include "Config.h"
#include "Creature.h"
#include "GridNotifiers.h"
#include "GridNotifiersImpl.h"
#include "Group.h"
#include "Player.h"
#include "ScriptMgr.h"
#include "StringConvert.h"
#include "StringFormat.h"
#include "TemucraftAddonMessage.h"
#include "ThreatManager.h"
#include <algorithm>
#include <deque>
#include <list>
#include <unordered_map>
#include <vector>

namespace
{
    constexpr char const* PREFIX = "HKR";

    struct Settings
    {
        bool enable = true;
        uint32 interval = 500;          // ms between messages in combat
        uint32 idleInterval = 3000;     // ms between messages out of combat
        float searchRange = 40.0f;      // yards
        std::vector<uint32> ranges = { 5, 8, 10, 15, 20, 30, 40 };
        uint32 ttdWindow = 10000;       // ms of health history used for time to die
        uint32 ttdMinWindow = 1500;     // ms of history needed before a time to die is sent
        uint32 ttdMax = 10;             // enemies per time to die message
    };
    Settings cfg;

    struct Sample { uint32 time; uint32 health; };

    struct Watcher
    {
        uint32 timer = 0;
        std::unordered_map<ObjectGuid, std::deque<Sample>> history;
    };
    std::unordered_map<ObjectGuid, Watcher> watchers;   // players whose addon asked

    void LoadSettings()
    {
        cfg.enable = sConfigMgr->GetOption<bool>("Temucraft.Rotation.Enable", true);
        cfg.interval = std::max<uint32>(200, sConfigMgr->GetOption<uint32>("Temucraft.Rotation.Interval", 500));
        cfg.idleInterval = std::max(cfg.interval, sConfigMgr->GetOption<uint32>("Temucraft.Rotation.IdleInterval", 3000));
        cfg.searchRange = std::clamp(sConfigMgr->GetOption<float>("Temucraft.Rotation.Range", 40.0f), 5.0f, 100.0f);
        cfg.ttdWindow = std::max<uint32>(2000, sConfigMgr->GetOption<uint32>("Temucraft.Rotation.TimeToDie.Window", 10000));
        cfg.ttdMinWindow = std::min(cfg.ttdWindow, sConfigMgr->GetOption<uint32>("Temucraft.Rotation.TimeToDie.MinWindow", 1500));
        cfg.ttdMax = std::clamp<uint32>(sConfigMgr->GetOption<uint32>("Temucraft.Rotation.TimeToDie.Max", 10), 1, 10);

        cfg.ranges.clear();
        std::string const rangeList = sConfigMgr->GetOption<std::string>("Temucraft.Rotation.Ranges", "5 8 10 15 20 30 40");
        for (std::string_view part : Acore::Tokenize(rangeList, ' ', false))
            if (Optional<uint32> r = Acore::StringTo<uint32>(part); r && *r > 0)
                cfg.ranges.push_back(*r);
        std::sort(cfg.ranges.begin(), cfg.ranges.end());
        cfg.ranges.erase(std::unique(cfg.ranges.begin(), cfg.ranges.end()), cfg.ranges.end());
        if (cfg.ranges.empty())
            cfg.ranges = { 8, 40 };
        if (cfg.ranges.size() > 12)
            cfg.ranges.resize(12);

        if (!cfg.enable)
            watchers.clear();
    }

    // Is the unit (a player, or a pet / guardian of one) on our side: the player, a group member, or theirs?
    bool OnOurSide(Player* player, Unit* who)
    {
        if (!who)
            return false;
        Unit* owner = who->GetCharmerOrOwnerOrSelf();
        if (owner == player)
            return true;
        Player* p = owner ? owner->ToPlayer() : nullptr;
        return p && player->IsInSameRaidWith(p);
    }

    // An enemy in combat with the player or the player's group.
    bool Engaged(Player* player, Unit* u)
    {
        if (!u->IsInCombat() || !player->IsValidAttackTarget(u))
            return false;
        if (u->GetThreatMgr().IsThreatenedBy(player))
            return true;
        if (OnOurSide(player, u->GetVictim()))
            return true;
        if (Group* group = player->GetGroup())
            for (GroupReference* ref = group->GetFirstMember(); ref; ref = ref->next())
                if (Player* member = ref->GetSource())
                    if (member != player && member->IsInMap(player) && u->GetThreatMgr().IsThreatenedBy(member))
                        return true;
        return false;
    }

    // haste in percent from a time multiplier (0.8 = 25% faster)
    float HastePct(float mod) { return mod > 0.0f ? (1.0f / mod - 1.0f) * 100.0f : 0.0f; }

    std::string GuidText(ObjectGuid guid) { return Acore::StringFormat("0x{:016X}", guid.GetRawValue()); }

    void Send(Player* player, Watcher& w, uint32 now)
    {
        std::list<Unit*> found;
        Acore::AnyUnfriendlyNoTotemUnitInObjectRangeCheck check(player, player, cfg.searchRange);
        Acore::UnitListSearcher<Acore::AnyUnfriendlyNoTotemUnitInObjectRangeCheck> searcher(player, found, check);
        Cell::VisitObjects(player, searcher, cfg.searchRange);

        struct Enemy { Unit* unit; float dist; };
        std::vector<Enemy> enemies;
        for (Unit* u : found)
            if (u != player && Engaged(player, u))
                enemies.push_back({ u, player->GetDistance(u) });
        std::sort(enemies.begin(), enemies.end(), [](Enemy const& a, Enemy const& b) { return a.dist < b.dist; });

        // status: haste and enemy counts per range
        std::string counts;
        for (uint32 range : cfg.ranges)
        {
            uint32 n = 0;
            for (Enemy const& e : enemies)
                if (e.dist <= float(range))
                    ++n;
            if (!counts.empty())
                counts += ',';
            counts += Acore::StringFormat("{}:{}", range, n);
        }
        TemucraftAddonSend(player, PREFIX, Acore::StringFormat("S~{:.2f}~{:.2f}~{:.2f}~{}",
            HastePct(player->m_modAttackSpeedPct[BASE_ATTACK]), HastePct(player->m_modAttackSpeedPct[RANGED_ATTACK]),
            HastePct(player->GetFloatValue(UNIT_MOD_CAST_SPEED)), counts));

        // time to die: health history of the enemies seen now; the others are forgotten
        std::unordered_map<ObjectGuid, std::deque<Sample>> kept;
        for (Enemy const& e : enemies)
        {
            auto& samples = kept[e.unit->GetGUID()];
            auto old = w.history.find(e.unit->GetGUID());
            if (old != w.history.end())
                samples = std::move(old->second);
            samples.push_back({ now, e.unit->GetHealth() });
            while (samples.size() > 2 && now - samples.front().time > cfg.ttdWindow)
                samples.pop_front();
        }
        w.history = std::move(kept);

        // target first, then by distance
        if (Unit* target = player->GetSelectedUnit())
        {
            auto it = std::find_if(enemies.begin(), enemies.end(), [target](Enemy const& e) { return e.unit == target; });
            if (it != enemies.end())
                std::rotate(enemies.begin(), it, it + 1);
        }

        std::string ttd;
        uint32 listed = 0;
        for (Enemy const& e : enemies)
        {
            if (listed >= cfg.ttdMax)
                break;
            auto const& samples = w.history[e.unit->GetGUID()];
            if (samples.size() < 2)
                continue;
            Sample const& first = samples.front();
            Sample const& last = samples.back();
            uint32 span = last.time - first.time;
            if (span < cfg.ttdMinWindow || last.health >= first.health)
                continue;
            double perMs = double(first.health - last.health) / double(span);
            uint32 seconds = uint32(std::min(3600.0, double(last.health) / perMs / 1000.0));
            if (!ttd.empty())
                ttd += ',';
            ttd += Acore::StringFormat("{}:{}", GuidText(e.unit->GetGUID()), seconds);
            ++listed;
        }
        if (!ttd.empty())
            TemucraftAddonSend(player, PREFIX, "T~" + ttd);
    }
}

class TemucraftRotationWorld : public WorldScript
{
public:
    TemucraftRotationWorld() : WorldScript("TemucraftRotationWorld", { WORLDHOOK_ON_AFTER_CONFIG_LOAD }) { }
    void OnAfterConfigLoad(bool /*reload*/) override { LoadSettings(); }
};

class TemucraftRotationPlayer : public PlayerScript
{
public:
    TemucraftRotationPlayer() : PlayerScript("TemucraftRotationPlayer",
        { PLAYERHOOK_ON_LOGOUT, PLAYERHOOK_ON_UPDATE, PLAYERHOOK_CAN_PLAYER_USE_PRIVATE_CHAT }) { }

    void OnPlayerLogout(Player* player) override { watchers.erase(player->GetGUID()); }

    void OnPlayerUpdate(Player* player, uint32 diff) override
    {
        if (watchers.empty())
            return;
        auto it = watchers.find(player->GetGUID());
        if (it == watchers.end())
            return;
        Watcher& w = it->second;
        w.timer += diff;
        uint32 wait = player->IsInCombat() ? cfg.interval : cfg.idleInterval;
        if (w.timer < wait)
            return;
        w.timer = 0;
        if (!player->IsInWorld() || player->IsBeingTeleported())
            return;
        Send(player, w, getMSTime());
    }

    using PlayerScript::OnPlayerCanUseChat;
    bool OnPlayerCanUseChat(Player* player, uint32 type, uint32 language, std::string& msg, Player* receiver) override
    {
        std::string body;
        if (!TemucraftAddonParse(player, type, language, msg, receiver, PREFIX, body))
            return true;
        if (body == "HI" && cfg.enable)
        {
            Watcher& w = watchers[player->GetGUID()];
            w.timer = cfg.idleInterval;   // answer on the next update
            TemucraftAddonSend(player, PREFIX, "OK~1");
        }
        else if (body == "BY")
            watchers.erase(player->GetGUID());
        return false;   // never shown as a whisper
    }
};

void AddTemucraftRotationScripts()
{
    new TemucraftRotationWorld();
    new TemucraftRotationPlayer();
}
