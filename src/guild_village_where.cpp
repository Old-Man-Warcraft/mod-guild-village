// modules/mod-guild-village/src/guild_village_where.cpp

#include "ScriptMgr.h"
#include "Configuration/Config.h"
#include "Creature.h"
#include "ScriptedGossip.h"
#include "GossipDef.h" // GOSSIP_MAX_MENU_ITEMS (AddMenuItem ASSERT -> SIGSEGV if exceeded)
#include "Player.h"
#include "Guild.h"
#include "Chat.h"
#include "WorldSession.h"
#include "DatabaseEnv.h"
#include "gv_common.h"
#include "ObjectAccessor.h"
#include "StringFormat.h"
#include "GuildMgr.h"
#include "Define.h"
#include "Log.h"

#include <string>
#include <unordered_map>
#include <vector>
#include <optional>
#include <algorithm>
#include <cctype>

// The upgrade vendor has a different CatalogRow layout and different gossip actions.
namespace GuildVillage::Directions
{
    // ---------- Lokalizace ----------
    enum class Lang { CS, EN };
    static inline Lang LangOpt()
    {
        return Lang::EN;
    }
    static inline char const* T(char const* cs, char const* en)
    {
        return (LangOpt() == Lang::EN) ? en : cs;
    }

    // ---------- phase pro guildu (pro kontrolu, že vesnici má) ----------
    static std::optional<uint32> LoadVillagePhase(uint32 guildId)
    {
        if (QueryResult r = WorldDatabase.Query(
            "SELECT phase FROM {} WHERE guild={}", Table("gv_guild"), guildId))
            return (*r)[0].Get<uint32>();
        return std::nullopt;
    }

    // ---------- Katalog položek ----------
    enum class Cat : uint8 { Trainers=1, Professions, Vendor, Portal, Objects, Others };

    static char const* CatToString(Cat cat)
    {
        switch (cat)
        {
            case Cat::Trainers:    return "trainers";
            case Cat::Professions: return "professions";
            case Cat::Vendor:      return "vendor";
            case Cat::Portal:      return "portal";
            case Cat::Objects:     return "objects";
            case Cat::Others:      return "others";
        }

        return "";
    }

    struct CatalogRow
    {
        uint32 id;
        Cat    cat;
        std::string key;
        std::string label_cs;
        std::string label_en;
        uint32 cost_mat1=0, cost_mat2=0, cost_mat3=0, cost_mat4=0;
        uint8  sort=0;
    };

    static std::vector<CatalogRow> LoadWhereCategoryRows(uint32 guildId, Cat cat, uint8 factionFilter)
    {
        std::vector<CatalogRow> out;
        char const* catName = CatToString(cat);
        if (!catName || !*catName)
            return out;

        if (QueryResult r = WorldDatabase.Query(
            "SELECT c.id, c.expansion_key, c.label_cs, c.label_en, c.sort_order "
            "FROM {} c "
            "INNER JOIN {} u ON u.guildId={} AND u.expansion_key=c.expansion_key "
            "WHERE c.category='{}' "
            "AND EXISTS ("
                "SELECT 1 FROM {} p "
                "WHERE p.expansion_key=c.expansion_key AND (p.faction={} OR p.faction=0)"
            ") "
            "ORDER BY c.sort_order, c.id",
            Table("gv_upgrade_catalog"), Table("gv_upgrades"), guildId,
            catName, Table("gv_upgrade_poi"), (uint32)factionFilter))
        {
            do
            {
                Field* f = r->Fetch();
                CatalogRow c;
                c.id        = f[0].Get<uint32>();
                c.key       = f[1].Get<std::string>();
                c.label_cs  = f[2].Get<std::string>();
                c.label_en  = f[3].Get<std::string>();
                c.sort      = f[4].Get<uint8>();
                c.cat       = cat;
                out.push_back(std::move(c));
            }
            while (r->NextRow());
        }
        return out;
    }

    static bool HasAnyPurchasedKey(uint32 guildId)
    {
        return WorldDatabase.Query(
            "SELECT 1 FROM {} WHERE guildId={} LIMIT 1", Table("gv_upgrades"), guildId) != nullptr;
    }

    static bool HasPurchasedKey(uint32 guildId, std::string const& key)
    {
        return WorldDatabase.Query(
            "SELECT 1 FROM {} WHERE guildId={} AND expansion_key='{}' LIMIT 1",
            Table("gv_upgrades"), guildId, key) != nullptr;
    }

    // ---------- Pomocné: převod category string -> Cat ----------
    static std::optional<Cat> CatFromString(std::string const& s)
    {
        if (s == "trainers")     return Cat::Trainers;
        if (s == "professions")  return Cat::Professions;
        if (s == "vendor")       return Cat::Vendor;
        if (s == "portal")       return Cat::Portal;
        if (s == "objects")      return Cat::Objects;
        if (s == "others")       return Cat::Others;
        return std::nullopt;
    }

    // ---------- Načtení katalogové položky podle ID ----------
    static std::optional<CatalogRow> LoadCatalogRowById(uint32 id)
    {
        if (QueryResult r = WorldDatabase.Query(
            "SELECT id, category, expansion_key, label_cs, label_en, cost_material1, cost_material2, cost_material3, cost_material4, sort_order "
            "FROM {} WHERE id={}", Table("gv_upgrade_catalog"), id))
        {
            Field* f = r->Fetch();

            std::string catStr = f[1].Get<std::string>();
            std::transform(catStr.begin(), catStr.end(), catStr.begin(), ::tolower);

            auto catOpt = CatFromString(catStr);
            if (!catOpt)
                return std::nullopt;

            CatalogRow c;
            c.id        = f[0].Get<uint32>();
            c.cat       = *catOpt;
            c.key       = f[2].Get<std::string>();
            c.label_cs  = f[3].Get<std::string>();
            c.label_en  = f[4].Get<std::string>();
            c.cost_mat1 = f[5].Get<uint32>();
            c.cost_mat2 = f[6].Get<uint32>();
            c.cost_mat3 = f[7].Get<uint32>();
            c.cost_mat4 = f[8].Get<uint32>();
            c.sort      = f[9].Get<uint8>();
            return c;
        }
        return std::nullopt;
    }
	
    // ---------- POI podpora ----------
    struct PoiRow
    {
        uint32 map; float x, y;
        uint32 icon, flags;
        uint32 poiId;             // pokud je 0, poslat fallback zprávu
        std::string name_cs, name_en;
    };

    static std::optional<PoiRow> LoadPoi(std::string const& key, uint8 factionFilter)
    {
        if (QueryResult r = WorldDatabase.Query(
            "SELECT map, pos_x, pos_y, icon, flags, poi_id, name_cs, name_en "
            "FROM {} WHERE expansion_key='{}' AND faction={} ",
            Table("gv_upgrade_poi"), key, (uint32)factionFilter))
        {
            Field* f = r->Fetch(); PoiRow p;
            p.map=f[0].Get<uint32>(); p.x=f[1].Get<float>(); p.y=f[2].Get<float>();
            p.icon=f[3].Get<uint32>(); p.flags=f[4].Get<uint32>();
            p.poiId=f[5].Get<uint32>();
            p.name_cs=f[6].Get<std::string>(); p.name_en=f[7].Get<std::string>();
            return p;
        }
        if (QueryResult r = WorldDatabase.Query(
            "SELECT map, pos_x, pos_y, icon, flags, poi_id, name_cs, name_en "
            "FROM {} WHERE expansion_key='{}' AND faction=0",
            Table("gv_upgrade_poi"), key))
        {
            Field* f = r->Fetch(); PoiRow p;
            p.map=f[0].Get<uint32>(); p.x=f[1].Get<float>(); p.y=f[2].Get<float>();
            p.icon=f[3].Get<uint32>(); p.flags=f[4].Get<uint32>();
            p.poiId=f[5].Get<uint32>();
            p.name_cs=f[6].Get<std::string>(); p.name_en=f[7].Get<std::string>();
            return p;
        }
        return std::nullopt;
    }

    // ---------- „Kde se nachází?“ UI ----------
    enum GossipAction : uint32
    {
        ACT_BACK_CATEGORY   = 9000,
        ACT_WHERE_ROOT      = 20000,
        ACT_WHERE_TRAINERS,
        ACT_WHERE_PROFESSIONS,
        ACT_WHERE_VENDOR,
        ACT_WHERE_PORTAL,
        ACT_WHERE_OBJECTS,
        ACT_WHERE_OTHERS,

        ACT_WHERE_ITEM_BASE = 21000
    };

	static void ShowWhereRoot(Player* player, Creature* creature)
    {
        ClearGossipMenuFor(player);

        AddGossipItemFor(player, 0, T("|cff00ff00Vyber si koho chceš najít:|r", "|cff00ff00Select who you want to find:|r"),
            GOSSIP_SENDER_MAIN, ACT_WHERE_ROOT);
        AddGossipItemFor(player, 0, "|cff808080---------------------------|r",
            GOSSIP_SENDER_MAIN, ACT_WHERE_ROOT);

        AddGossipItemFor(player, GOSSIP_ICON_BATTLE,     T("Trenér", "Trainers"),      GOSSIP_SENDER_MAIN, ACT_WHERE_TRAINERS);
        AddGossipItemFor(player, GOSSIP_ICON_TRAINER,    T("Profese", "Professions"),  GOSSIP_SENDER_MAIN, ACT_WHERE_PROFESSIONS);
        AddGossipItemFor(player, GOSSIP_ICON_VENDOR,     T("Obchodníci", "Vendors"),   GOSSIP_SENDER_MAIN, ACT_WHERE_VENDOR);
        AddGossipItemFor(player, GOSSIP_ICON_INTERACT_1, T("Portály", "Portals"),      GOSSIP_SENDER_MAIN, ACT_WHERE_PORTAL);
        AddGossipItemFor(player, GOSSIP_ICON_INTERACT_1, T("Objekty", "Objects"),      GOSSIP_SENDER_MAIN, ACT_WHERE_OBJECTS);
        AddGossipItemFor(player, GOSSIP_ICON_TABARD,     T("Ostatní", "Others"),       GOSSIP_SENDER_MAIN, ACT_WHERE_OTHERS);

        SendGossipMenuFor(player, 1, creature->GetGUID());
    }
	
	static void ShowWhereCategory(Player* player, Creature* creature, Cat cat, uint8 factionFilter)
    {
        ClearGossipMenuFor(player);

        Guild* g = player->GetGuild();
        if (!g) { SendGossipMenuFor(player, 1, creature->GetGUID()); return; }

        if (!HasAnyPurchasedKey(g->GetId()))
        {
            ChatHandler(player->GetSession()).SendSysMessage(T("Zatím nic zakoupeno.", "Nothing purchased yet."));
            ShowWhereRoot(player, creature);
            return;
        }

        auto all = LoadWhereCategoryRows(g->GetId(), cat, factionFilter);

        // The Back button occupies the final gossip slot.
        constexpr std::size_t MaxDirections = GOSSIP_MAX_MENU_ITEMS - 1;
        std::size_t shownCount = 0;
        bool truncated = false;
        for (auto const& c : all)
        {
            if (shownCount >= MaxDirections)
            {
                truncated = true;
                break;
            }

            std::string label = (LangOpt() == Lang::EN ? c.label_en : c.label_cs);
            AddGossipItemFor(player, GOSSIP_ICON_CHAT, label, GOSSIP_SENDER_MAIN, ACT_WHERE_ITEM_BASE + c.id);
            ++shownCount;
        }

        if (truncated)
            ChatHandler(player->GetSession()).SendSysMessage(
                T("Seznam je příliš dlouhý; část položek je skrytá (limit menu).",
                  "The list is too long; some entries are hidden (menu limit)."));

        if (shownCount == 0)
        {
            ChatHandler(player->GetSession()).SendSysMessage(
                T("V této kategorii nemáš nic zakoupeno.", "You have no purchased items in this category."));
            ShowWhereRoot(player, creature);
            return;
        }

        AddGossipItemFor(player, GOSSIP_ICON_TAXI, T("Zpět", "Back"), GOSSIP_SENDER_MAIN, ACT_WHERE_ROOT);
        SendGossipMenuFor(player, 1, creature->GetGUID());
    }

    // ---------- NPC skript jen pro „Where is it?“ ----------
    class npc_gv_where : public CreatureScript
    {
    public:
        npc_gv_where() : CreatureScript("npc_gv_where") { }

        bool OnGossipHello(Player* player, Creature* creature) override
        {

            Guild* g = player->GetGuild();
            if (!g)
            {
                ChatHandler(player->GetSession()).SendSysMessage(T("Nejsi v guildě.", "You are not in a guild."));
                return true;
            }
            if (!LoadVillagePhase(g->GetId()).has_value())
            {
                ChatHandler(player->GetSession()).SendSysMessage(T("Tvoje guilda nevlastní vesnici.", "Your guild does not own a village."));
                return true;
            }

            ChatHandler(player->GetSession()).SendSysMessage(T("Navigace vesnice (Where is it?).", "Village navigation (Where is it?)."));
            ShowWhereRoot(player, creature);
            return true;
        }

        bool OnGossipSelect(Player* player, Creature* creature, uint32 sender, uint32 action) override
        {
            if (sender != GOSSIP_SENDER_MAIN)
                return false;

            Guild* g = player->GetGuild();
            if (!g) { CloseGossipMenuFor(player); return true; }
            auto phaseOpt = LoadVillagePhase(g->GetId());
            if (!phaseOpt) { CloseGossipMenuFor(player); return true; }

            // frakce pro šablony/POI: 1=Alliance, 2=Horde
            uint8 factionFilter = (player->GetTeamId() == TEAM_ALLIANCE) ? 1 : 2;

            switch (action)
            {
                case ACT_BACK_CATEGORY:     CloseGossipMenuFor(player); return true;

                case ACT_WHERE_ROOT:        ShowWhereRoot(player, creature);                                return true;
                case ACT_WHERE_TRAINERS:    ShowWhereCategory(player, creature, Cat::Trainers,    factionFilter); return true;
                case ACT_WHERE_PROFESSIONS: ShowWhereCategory(player, creature, Cat::Professions, factionFilter); return true;
                case ACT_WHERE_VENDOR:      ShowWhereCategory(player, creature, Cat::Vendor,      factionFilter); return true;
                case ACT_WHERE_PORTAL:      ShowWhereCategory(player, creature, Cat::Portal,      factionFilter); return true;
                case ACT_WHERE_OBJECTS:     ShowWhereCategory(player, creature, Cat::Objects,     factionFilter); return true;
                case ACT_WHERE_OTHERS:      ShowWhereCategory(player, creature, Cat::Others,      factionFilter); return true;
                default: break;
            }

            // Klik na konkrétní položku – podle ID v gv_upgrade_catalog (bez menustate cache)
            if (action >= ACT_WHERE_ITEM_BASE && action < ACT_WHERE_ITEM_BASE + 1000000)
            {
                uint32 catalogId = action - ACT_WHERE_ITEM_BASE;

                Guild* g2 = player->GetGuild();
                if (!g2) { CloseGossipMenuFor(player); return true; }

                auto rowOpt = LoadCatalogRowById(catalogId);
                if (!rowOpt)
                {
                    ShowWhereRoot(player, creature);
                    return true;
                }

                CatalogRow const& c = *rowOpt;

                // Musí být zakoupeno (ochrana proti “starému” / ručně poslanému actionu)
                if (!HasPurchasedKey(g2->GetId(), c.key))
                {
                    ChatHandler(player->GetSession()).SendSysMessage(
                        T("Tato položka není zakoupena.", "This item is not purchased."));
                    ShowWhereCategory(player, creature, c.cat, factionFilter);
                    return true;
                }

                auto poiOpt = LoadPoi(c.key, factionFilter);
                if (!poiOpt)
                {
                    ChatHandler(player->GetSession()).SendSysMessage(
                        T("Pro tuto položku není definován POI.", "No POI defined for this item."));
                    ShowWhereCategory(player, creature, c.cat, factionFilter);
                    return true;
                }

                auto const& poi = *poiOpt;

                if (player->GetMapId() == poi.map && poi.poiId != 0)
                {
                    player->PlayerTalkClass->SendPointOfInterest(poi.poiId);
                }
                else
                {
                    std::string msg = (LangOpt() == Lang::EN)
                        ? Acore::StringFormat("Target is on map {} (X: {:.1f}, Y: {:.1f})", poi.map, poi.x, poi.y)
                        : Acore::StringFormat("Cíl je na mapě {} (X: {:.1f}, Y: {:.1f})", poi.map, poi.x, poi.y);

                    ChatHandler(player->GetSession()).SendSysMessage(msg.c_str());
                }

                ShowWhereCategory(player, creature, c.cat, factionFilter);
                return true;
            }

            CloseGossipMenuFor(player);
            return true;
        }
    };
} // namespace GuildVillage::Directions

// ---------- Registrace ----------
void RegisterGuildVillageWhere()
{
    new GuildVillage::Directions::npc_gv_where();
}
