/*
 * Copyright (C) 2008-2010 Trinity <http://www.trinitycore.org/>
 * Copyright (C) 2005-2009 MaNGOS <http://getmangos.com/>
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA 02111-1307 USA
 */

#include "ObjectMgr.h"
#include "AuctionHouseMgr.h"
#include "Config.h"
#include "Player.h"
#include "WorldSession.h"
#include "GameTime.h"
#include <sstream>
#include <unordered_map>
#include "DatabaseEnv.h"
#include "ScriptMgr.h"

#include "AuctionHouseBot.h"
#include "AuctionHouseBotCommon.h"
#include "AuctionHouseSearcher.h"

using namespace std;

AuctionHouseBot::AuctionHouseBot(uint32 account, uint32 id)
{
    _account        = account;
    _id             = id;

    _lastrun_a_sec  = time(NULL);
    _lastrun_h_sec  = time(NULL);
    _lastrun_n_sec  = time(NULL);

    _allianceConfig = NULL;
    _hordeConfig    = NULL;
    _neutralConfig  = NULL;
}

AuctionHouseBot::~AuctionHouseBot()
{
    // Nothing
}

//
// NORG FORK: this now indexes a WEIGHTED vector instead of a std::set.
//
// Each item id appears in the pool `weight` times (see AHBConfig::BuildWeightedBins),
// so the caller's plain urand(0, size-1) becomes a weighted draw with no change
// to the call sites beyond which container they name.
//
// Two upstream defects fixed while changing the signature:
//   1. the pool was taken BY VALUE, deep-copying the entire item pool on every
//      single listing -- at the 10,000-listing target that is a lot of copying
//      for nothing. It is now a const reference.
//   2. std::advance over a std::set is O(n); a vector index is O(1).
//
// The bounds check is new and load-bearing: the weighted vectors are rebuilt at
// startup, and an empty pool with the old code would have advanced an iterator
// off the end and dereferenced it.
//
//
// NORG FORK: is this an item the bot itself puts up for sale?
//
// Used only by the bot-ask cap in the buyer. The seller draws from a per-quality pool
// split into ITEMS and TRADE GOODS, so both have to be consulted -- checking one bin
// silently leaves half the catalogue uncapped, and which half depends on the item
// class, so it would look like the fix worked for some items and not others.
//
// Membership is tested against the BIN SETS, not the *Weighted vectors the seller
// draws from: the weighted vectors repeat entries to bias selection, so they answer
// "how often" rather than "whether", and a set lookup is O(log n) instead of a scan.
//
//
// NORG FORK: how much more a FARMED MATERIAL is worth than a vendor-trash item of the
// same colour.
//
// The bot prices everything off `item_template.SellPrice`, which is derived from item
// level and quality and knows nothing about demand. That makes a stack of Runecloth and
// a useless white belt worth the same, which is wrong in the one direction players
// notice: cloth, ore, herbs and leather are what people actually farm, and every one of
// them is Quality 1 (white). The per-quality config cannot separate them -- there are
// `percent*tradegoods` columns for how much STOCK is trade goods, but no price columns.
// The item CLASS can: class 7 is Trade Goods.
//
// (!) IT SCALES THE ASK AND THE BID BY THE SAME FACTOR, AND THAT IS WHAT MAKES IT SAFE.
// The spread -- and therefore the no-arbitrage invariant `bid < min ask` -- is a RATIO,
// so multiplying both sides leaves it untouched. Scaling only the bid would reintroduce
// exactly the defect this fork exists to close: the buyer paying more than the item can
// be bought from the bot for.
//
// (!) THE bot-ask CAP BELOW MUST APPLY THE SAME FACTOR. It recomputes the minimum ask
// from GetMinPrice() rather than reading what the seller charged, so if the seller
// doubles a price and the cap does not, the cap clamps every trade good back down and
// the premium silently does nothing.
//
// 100 = no premium, which is the default and reproduces the previous behaviour exactly.
static uint32 TradeGoodsPremium(AHBConfig* config, ItemTemplate const* prototype)
{
    if (!prototype || prototype->Class != ITEM_CLASS_TRADE_GOODS)
    {
        return 100;
    }
    uint32 const pct = sConfigMgr->GetOption<uint32>("AuctionHouseBot.TradeGoodsPremium", 100);
    return pct < 100 ? 100 : pct;
}

//
// ===========================================================================
// NORG FORK: item VALUE -- scarcity and desirability.
//
// The bot prices everything from item_template.SellPrice, which Blizzard derives
// from item level and quality. That carries no information about how hard an item
// is to GET, and none at all about whether anyone WANTS it. Measured on this world:
// tradeable epics dropping at >=5% vendor for 3.4g, ones dropping at <0.1% vendor
// for 4.1g. A one-in-two-thousand world drop and a common one price identically.
//
// Two layers fix that, and they are deliberately different in character:
//
//   RARITY   automatic, universal, MILD (x1 - x4.5). Derived from the loot tables
//            at startup, applies to every item at every quality. A genuinely rare
//            piece fetches a premium everywhere, not just in a curated list.
//
//   REPUTATION  curated, narrow, STRONG (x2.5 / x4). A hand-tagged list, because
//            desirability is the one thing no column in this database records.
//            Set completion is the clearest example: the tier-1 BoE belts and
//            bracers below are Molten Core TRASH drops -- not rare at all -- and
//            valuable purely because they finish a set.
//
// (!) BOTH SCALE THE ASK AND THE BID TOGETHER, which is what makes them safe. The
// spread -- and therefore the no-arbitrage invariant bid < min ask -- is a RATIO,
// so multiplying the shared BASE leaves it exactly where it was. Never apply one of
// these to only one side; that is how the white-tier money printer happened.
//
// (!) ITEM LEVEL IS ALREADY IN HERE and must not be added again. SellPrice is
// derived from ilvl, so an ilvl-264 epic starts ~4x above an ilvl-50 one before any
// multiplier (measured: epics avg 2.53g under ilvl 60, 9.33g at ilvl 200+). An
// earlier draft multiplied by ilvl explicitly and produced 976g for a Northrend
// rare nobody has heard of, outranking a Krol Blade.
// ===========================================================================
//

static std::unordered_map<uint32, float>  g_norgRarity;
static std::unordered_map<uint32, float>  g_norgRep;
static std::unordered_map<uint32, uint32> g_norgFlatBase;   // copper, bypasses both
//
// (!) FARM CAP -- the ceiling on what the bot will PAY for an item, derived from how
// fast the item can actually be farmed. Without it the value layer can be pointed at a
// bad loot row and turned into a money printer: Obsidian Greathelm is an EPIC that drops
// at 4-9% from level 18-24 NORMAL mobs, which at its unguarded price is ~16g per kill
// against a 0.009g norm for that level -- about 1800x. Blue Dragonspawn (npc 193, 7 live
// spawns) likewise drops ilvl-100 TBC epics at 30% and 70%.
//
// (!) ONLY OPEN-WORLD, NON-BOSS SOURCES COUNT. A raid or dungeon boss is lockout-gated,
// so its drop rate says nothing about farmability -- counting those flagged 780 items
// (every Icecrown 5-man epic) as exploitable when none of them are. Instanced maps come
// from instance_template; rank 3 is excluded separately for world bosses.
//
// (!) IT CAPS THE BID ONLY, NEVER THE ASK. Lowering a bid can only WIDEN the spread, so
// the no-arbitrage invariant (bid < min ask) is preserved by construction. Capping the
// ask instead would invert it and create the very exploit this exists to stop.
//
static std::unordered_map<uint32, uint32> g_norgFarmCap;    // copper, ceiling on the BID
static uint32 g_norgTwinkFloor = 0;                         // copper, floor for low-level BoE gear

// Randomized buy delay -- declared here because BuildNorgValueTables reads the
// config into them, and that runs well above the delay code itself.
static bool     g_norgDelayReady   = false;
static uint32   g_norgDelayEnabled = 1;
static uint32   g_norgDelayTierA   = 10000;      // copper: below this, tier A
static uint32   g_norgDelayTierB   = 200000;     // copper: below this, tier B
static uint32   g_norgDelayTierC   = 2000000;    // copper: below this, tier C

static bool g_norgValueBuilt = false;

static void BuildNorgValueTables()
{
    g_norgValueBuilt = true;

    if (sConfigMgr->GetOption<uint32>("AuctionHouseBot.RarityPremium", 0) == 0)
    {
        return;                     // feature off: leave every table empty
    }

    //
    // (!) EVERY LOOT SOURCE, NOT JUST creature_loot_template. Light Leather shows
    // 0.215% there because leather comes from SKINNING (93%), and Copper Ore has no
    // creature row at all because it comes from mining nodes (100%). Consulting only
    // creature loot would have priced both as ultra-rare and inflated the two most
    // common materials on the server by orders of magnitude.
    //
    QueryResult r = WorldDatabase.Query(
        "SELECT Item, MAX(c) FROM ("
        "  SELECT Item, MAX(Chance) c FROM creature_loot_template   GROUP BY Item UNION ALL"
        "  SELECT Item, MAX(Chance)   FROM reference_loot_template  GROUP BY Item UNION ALL"
        "  SELECT Item, MAX(Chance)   FROM skinning_loot_template   GROUP BY Item UNION ALL"
        "  SELECT Item, MAX(Chance)   FROM gameobject_loot_template GROUP BY Item UNION ALL"
        "  SELECT Item, MAX(Chance)   FROM fishing_loot_template    GROUP BY Item UNION ALL"
        "  SELECT Item, MAX(Chance)   FROM item_loot_template       GROUP BY Item UNION ALL"
        "  SELECT Item, MAX(Chance)   FROM prospecting_loot_template GROUP BY Item UNION ALL"
        "  SELECT Item, MAX(Chance)   FROM milling_loot_template    GROUP BY Item UNION ALL"
        "  SELECT Item, MAX(Chance)   FROM disenchant_loot_template GROUP BY Item"
        ") u GROUP BY Item");

    uint32 banded = 0;
    if (r)
    {
        do
        {
            Field* f = r->Fetch();
            uint32 const item = f[0].Get<uint32>();
            float  const pct  = f[1].Get<float>();

            //
            // (!) A CHANCE OF ZERO MEANS "REFERENCED FROM ANOTHER TABLE", NOT "NEVER
            // DROPS". Treating it as ultra-rare would hand a 4.5x premium to a large
            // slice of the catalogue for no reason. Unknown means no adjustment.
            //
            if (pct <= 0.0f)
            {
                continue;
            }

            float mult;
            if      (pct >= 1.0f)  { continue;      }   // common: no premium at all
            else if (pct >= 0.3f)  { mult = 1.5f;   }
            else if (pct >= 0.1f)  { mult = 2.5f;   }
            else if (pct >= 0.03f) { mult = 3.5f;   }
            else                   { mult = 4.5f;   }

            g_norgRarity[item] = mult;
            ++banded;
        } while (r->NextRow());
    }

    //
    // Reputation. Item ids rather than names so a locale or a rename cannot silently
    // empty this list; the names are here for the reader.
    //
    // (!) THE TIER-1 BoE BELTS AND BRACERS (16799-16864) ARE THE POINT OF THIS LIST.
    // They are Molten Core trash drops -- common, low rarity, no scarcity premium --
    // and they are among the most sought-after tradeable items in the game because
    // they complete a tier set. No column in this database expresses that. Any purely
    // data-driven scheme prices them as ordinary junk.
    //
    static uint32 const iconic[] = {
        2244,  /* Krol Blade                  */ 3475,  /* Cloak of Flames             */
        942,   /* Freezing Band               */ 833,   /* Lifestone                   */
        14557, /* The Lion Horn of Stormwind  */ 1728,  /* Teebu's Blazing Longsword   */
    };
    static uint32 const wellKnown[] = {
        811,   /* Axe of the Deep Woods       */ 810,   /* Hammer of the Northern Wind */
        2163,  /* Shadowblade                 */ 812,   /* Glowing Brightwood Staff    */
        2099,  /* Dwarven Hand Cannon         */ 14552, /* Stockade Pauldrons          */
        3075,  /* Eye of Flame                */ 2825,  /* Bow of Searing Arrows       */
        9425,  /* Pendulum of Doom            */ 2243,  /* Hand of Edward the Odd      */
        12640, /* Lionheart Helm              */
        /* --- tier 1 BoE set pieces --- */
        16799, 16802, 16804, 16806, 16817, 16819, 16825, 16827,
        16828, 16830, 16838, 16840, 16850, 16851, 16857, 16858, 16861, 16864,
        /* --- TBC BoE --- */
        //
        // (!) 24122 Coronet of Verdant Flame and 24123 Circlet of Arcane Might were
        // REMOVED 2026-08-21. Not for taste -- npc 193 Blue Dragonspawn, a level 50-51
        // elite with 7 live spawns on Kalimdor, drops them at 30% and 70%, alongside
        // other TBC items (ilvl 84-100) that have no business on a vanilla creature.
        // That loot row is a DATA ANOMALY and it is farmable: even uncurated the pair
        // pays ~43g per kill against a 0.049g norm for that level. A x2.5 here would
        // have multiplied an existing exploit. Fix the loot table before re-adding.
        //
        30044, 32540, 32541,
        /* --- WotLK BoE --- */
        39194, 39235, 39283, 39310, 50069,
        //
        // --- vanilla world-drop epics, added 2026-08-21. Same family as the entries
        // above. All sit at 0.1-0.475% AGGREGATE availability with vendor prices under
        // 10g, and their only loot rows are reference-table rows at Chance 0, so the
        // automatic rarity band cannot see them at all -- the bot was paying 10-60g for
        // an epic. Fiery War Axe and Flurry Axe are the best known. Farming them is not
        // a gold exploit: at 0.375% availability, 148g per Flurry Axe works out to about
        // 0.55g per kill, well under simply killing things for coin.
        //
        870,   /* Fiery War Axe               */ 869,   /* Dazzling Longsword          */
        873,   /* Staff of Jordan             */ 1204,  /* The Green Tower             */
        2801,  /* Blade of Hanna              */ 2164,  /* Gut Ripper                  */
        868,   /* Ardent Custodian            */ 1169,  /* Blackskull Shield           */
        1447,  /* Ring of Saviors             */ 940,   /* Robes of Insight            */
        867,   /* Gloves of Holy Might        */ 1980,  /* Underworld Band             */
        871,   /* Flurry Axe                  */
    };

    for (uint32 id : iconic)    { g_norgRep[id] = 4.0f;  }
    for (uint32 id : wellKnown) { g_norgRep[id] = 2.5f;  }

    //
    // (!) A FLAT BASE, NOT A MULTIPLIER, AND IT BYPASSES BOTH LAYERS ABOVE.
    // The Hyacinth Macaw is the rarest tradeable drop in the game (0.02%) and vendors
    // for 10 SILVER, because it is an ilvl-20 vanity pet. No multiple of ten silver
    // reaches a fair price -- 4.5 x 4 still lands at 36g. Multipliers cannot fix a
    // base that is wrong by three orders of magnitude, so this one item gets a price.
    // 40g base x the quality-4 buyer multiplier (20) = 800g paid, ~1450g to buy.
    //
    g_norgFlatBase[8494] = 400000;   /* Parrot Cage (Hyacinth Macaw) */
    //
    // (!) RARE COMPANION PETS, added 2026-08-21. SAME REASON AS THE MACAW ABOVE, and the
    // inversion it caused was measurable: the bot paid 37.5g for a Calico Cat -- a pet a
    // VENDOR sells on demand -- and 0.8g for an Azure Whelpling, one of the rarest drops
    // in the game. Vanity items carry a vendor price near zero no matter how sought after
    // they are, so neither the rarity band nor a reputation multiplier can reach a sane
    // number; only a flat base can. Vendor-stocked pets are deliberately NOT listed here:
    // the NpcItems vendor cap already handles them.
    //
    // (!) EVERY VALUE BELOW IS CHEESE-GUARDED at price x drop_chance <= ~1.5g per kill,
    // so farming one is never better than ordinary killing. The guard BINDS on the last
    // four -- their fame would justify more, but their drop rate does not permit it. Do
    // not raise these without redoing that arithmetic; Black Tabby at 16.79% is a 9g pet
    // precisely because it drops often enough to be farmed.
    //
    g_norgFlatBase[29960] =  500000;   /* Captured Firefly              0.05%  -> 150g */
    g_norgFlatBase[34535] = 1333333;   /* Azure Whelpling               0.10%  -> 400g */
    g_norgFlatBase[10822] = 1000000;   /* Dark Whelpling                0.10%  -> 300g */
    g_norgFlatBase[8498]  = 1000000;   /* Tiny Emerald Whelpling        0.10%  -> 300g */
    g_norgFlatBase[48116] =  500000;   /* Gundrak Hatchling             0.10%  -> 150g */
    g_norgFlatBase[48126] =  666666;   /* Razzashi Hatchling            0.20%  -> 200g */
    g_norgFlatBase[8499]  =  500000;   /* Tiny Crimson Whelpling        1.00%  -> 150g guard */
    g_norgFlatBase[20769] =  263157;   /* Disgusting Oozeling           1.90%  ->  79g guard */
    g_norgFlatBase[8492]  =  142045;   /* Parrot Cage (Green Wing Macaw) 3.52% ->  43g guard */
    g_norgFlatBase[8491]  =   29779;   /* Cat Carrier (Black Tabby)    16.79%  ->   9g guard */

    //
    // Farm cap. GuardGoldPerKill is what a player may earn per kill by farming an item
    // for the bot; anything above it is priced down. Default 4g, roughly 10x the raw gold
    // a mob of the relevant level drops here (measured: 0.034g at 40-49, 0.049g at 50-59),
    // which leaves rare-drop farming clearly worthwhile without making it a printer.
    //
    // Twink floor, in COPPER. 25000 = 2.5g base, which lands a 1-19 blue at 30g, a
    // 20-29 blue at 40g and a 30-39 blue at 50g -- worth chasing, an order of magnitude
    // below the iconic tier (Krol Blade 1452g), and nowhere near retail twink pricing.
    g_norgTwinkFloor = sConfigMgr->GetOption<uint32>("AuctionHouseBot.TwinkFloorCopper", 25000);

    // Randomized buy delay. Tier boundaries are what the BOT PAYS, in copper.
    g_norgDelayEnabled = sConfigMgr->GetOption<uint32>("AuctionHouseBot.BuyDelay.Enable", 1);
    g_norgDelayTierA   = sConfigMgr->GetOption<uint32>("AuctionHouseBot.BuyDelay.TierA", 10000);
    g_norgDelayTierB   = sConfigMgr->GetOption<uint32>("AuctionHouseBot.BuyDelay.TierB", 200000);
    g_norgDelayTierC   = sConfigMgr->GetOption<uint32>("AuctionHouseBot.BuyDelay.TierC", 2000000);
    LOG_INFO("module", "AHBot NORG: buy delay {} -- tiers at {}c / {}c / {}c",
             g_norgDelayEnabled ? "ENABLED" : "disabled", g_norgDelayTierA, g_norgDelayTierB, g_norgDelayTierC);

    uint32 const guardGold = sConfigMgr->GetOption<uint32>("AuctionHouseBot.GuardGoldPerKill", 4);
    uint32 capped = 0;
    if (guardGold > 0)
    {
        QueryResult fc = WorldDatabase.Query(
            "SELECT Item, MAX(c) FROM ("
            "  SELECT clt.Item Item, MAX(clt.Chance) c FROM creature_loot_template clt"
            "    JOIN creature_template ct ON ct.entry = clt.Entry"
            "   WHERE clt.Item>0 AND clt.Chance>0 AND ct.rank NOT IN (2,3)"
            "     AND (SELECT COUNT(*) FROM creature c WHERE c.id=ct.entry"
            "           AND c.map NOT IN (SELECT map FROM instance_template)) >= 5"
            "   GROUP BY clt.Item"
            "  UNION ALL SELECT Item, MAX(Chance) FROM fishing_loot_template  WHERE Item>0 AND Chance>0 GROUP BY Item"
            "  UNION ALL SELECT Item, MAX(Chance) FROM skinning_loot_template WHERE Item>0 AND Chance>0 GROUP BY Item"
            "  UNION ALL"
            "  SELECT r.Item, MAX(p.Chance*(CASE WHEN r.Chance>0 THEN r.Chance"
            "                                    WHEN g.z>0 THEN 100.0/g.z ELSE 100.0 END)/100.0)"
            "    FROM reference_loot_template r"
            "    JOIN (SELECT Entry,GroupId,SUM(CASE WHEN Chance=0 THEN 1 ELSE 0 END) z"
            "            FROM reference_loot_template GROUP BY Entry,GroupId) g"
            "      ON g.Entry=r.Entry AND g.GroupId=r.GroupId"
            "    JOIN creature_loot_template p ON p.Reference=r.Entry"
            "    JOIN creature_template ct2 ON ct2.entry=p.Entry"
            "   WHERE r.Item>0 AND p.Chance>0 AND ct2.rank NOT IN (2,3)"
            "     AND (SELECT COUNT(*) FROM creature c2 WHERE c2.id=ct2.entry"
            "           AND c2.map NOT IN (SELECT map FROM instance_template)) >= 5"
            "   GROUP BY r.Item"
            ") u GROUP BY Item");
        if (fc)
        {
            do
            {
                Field* f = fc->Fetch();
                uint32 const item = f[0].Get<uint32>();
                float  const pct  = f[1].Get<float>();
                if (pct <= 0.0f)
                {
                    continue;
                }
                //
                // cap = guard gold per kill / drop chance. A 0.02% drop yields a cap in the
                // tens of thousands of gold, i.e. no practical ceiling; only genuinely
                // farmable rates produce a cap that ever binds.
                //
                double const cap = (double(guardGold) * 10000.0) / (double(pct) / 100.0);
                if (cap < 4294967295.0)
                {
                    g_norgFarmCap[item] = static_cast<uint32>(cap);
                    ++capped;
                }
            } while (fc->NextRow());
        }
    }

    LOG_INFO("module", "AHBot NORG: farm cap built -- {} items have a farmability ceiling (guard {}g/kill)", capped, guardGold);
    LOG_INFO("module", "AHBot NORG: value tables built -- {} items banded by rarity, {} tagged by reputation, {} flat-priced",
             banded, uint32(g_norgRep.size()), uint32(g_norgFlatBase.size()));
}

//
// The base price every other calculation starts from. Replaces a bare
// prototype->SellPrice at the seller, the buyer, and the bot-ask cap -- all three,
// or the caps clamp against a base the seller never used.
//
static uint32 NorgEffectiveBase(AHBConfig* config, ItemTemplate const* prototype)
{
    if (!prototype)
    {
        return 0;
    }

    if (!g_norgValueBuilt)
    {
        BuildNorgValueTables();
    }

    auto flat = g_norgFlatBase.find(prototype->ItemId);
    if (flat != g_norgFlatBase.end())
    {
        return flat->second;
    }

    float mult = 1.0f;

    //
    // (!) A VENDOR-SOLD ITEM IS NEVER RARE, WHATEVER THE LOOT TABLE SAYS. Caught in
    // validation: Weak Flux is stocked by 220 VENDORS and also drops at 0.02%, so the
    // band handed it the full x4.5 ultra-rare premium and it listed at 43x vendor --
    // a few-copper crafting reagent priced like a chase item. Crystal Vial (114
    // vendors) had the same problem. Scarcity means hard to OBTAIN, and nothing on
    // sale at every trade goods vendor is hard to obtain. Same NpcItems gate the
    // vendor cap uses.
    //
    bool const vendorSold = config && config->NpcItems.find(prototype->ItemId) != config->NpcItems.end();

    auto rar = g_norgRarity.find(prototype->ItemId);
    if (!vendorSold && rar != g_norgRarity.end()) { mult *= rar->second; }

    auto rep = g_norgRep.find(prototype->ItemId);
    if (rep != g_norgRep.end())    { mult *= rep->second; }

    uint32 base = static_cast<uint32>(prototype->SellPrice * mult);

    //
    // (!) TWINK FLOOR. Low-level BoE gear is among the most sought-after tradeable
    // content in the game and the formula prices it at NOTHING: measured, the 53 BoE
    // blues in the 1-19 bracket average 2g, and SHADOWFANG -- the best known twink
    // weapon there is -- vendors for 30 SILVER and so paid 3.6g before its band.
    //
    // (!) IT IS A FLOOR, NOT A MULTIPLIER, AND THAT IS THE WHOLE POINT. SellPrice is
    // derived from item level, so a level-19 blue starts orders of magnitude below a
    // level-60 one. Even the full x4 reputation tier only lifts Shadowfang to 8g. Same
    // wall as the Hyacinth Macaw above: a multiplier cannot repair a base that is wrong
    // by orders of magnitude, only a price can.
    //
    // (!) APPLIED TO THE BASE, so the ask rises with the bid and the no-arbitrage
    // invariant (bid < min ask) is untouched. Flooring the bid alone would invert it.
    //
    // Safe from farming BY MEASUREMENT, not by hope: 50 of the 54 items in the 1-19
    // bracket have NO grindable open-world source at all, and the four that do drop at
    // 0.04-0.06%, where the farm cap sits above 6000g and never binds. The farm cap runs
    // AFTER this, so any twink item that IS farmable still gets pulled back down.
    //
    if (g_norgTwinkFloor > 0 && prototype->Quality >= ITEM_QUALITY_RARE
        && prototype->Bonding == BIND_WHEN_EQUIPPED
        && prototype->RequiredLevel >= 1 && prototype->RequiredLevel <= 39)
    {
        // Scales with the bracket so a 39 twink outranks a 19 twink, and the existing
        // formula still wins wherever it is already higher -- the floor lifts the bottom,
        // it never flattens the ordering above it.
        uint32 const bracket = (prototype->RequiredLevel <= 19) ? 0
                             : (prototype->RequiredLevel <= 29) ? 1 : 2;
        uint32 const floorBase = g_norgTwinkFloor + (g_norgTwinkFloor * bracket) / 3;
        if (base < floorBase) { base = floorBase; }
    }

    return base;
}

static bool BotSellsItem(AHBConfig* config, ItemTemplate const* prototype)
{
    if (!config || !prototype)
    {
        return false;
    }

    switch (prototype->Quality)
    {
        case 0: return config->GreyItemsBin.count(prototype->ItemId)   || config->GreyTradeGoodsBin.count(prototype->ItemId);
        case 1: return config->WhiteItemsBin.count(prototype->ItemId)  || config->WhiteTradeGoodsBin.count(prototype->ItemId);
        case 2: return config->GreenItemsBin.count(prototype->ItemId)  || config->GreenTradeGoodsBin.count(prototype->ItemId);
        case 3: return config->BlueItemsBin.count(prototype->ItemId)   || config->BlueTradeGoodsBin.count(prototype->ItemId);
        case 4: return config->PurpleItemsBin.count(prototype->ItemId) || config->PurpleTradeGoodsBin.count(prototype->ItemId);
        case 5: return config->OrangeItemsBin.count(prototype->ItemId) || config->OrangeTradeGoodsBin.count(prototype->ItemId);
        case 6: return config->YellowItemsBin.count(prototype->ItemId) || config->YellowTradeGoodsBin.count(prototype->ItemId);
        default: return false;
    }
}

//
// NORG FORK: the ONE place the bot bid is computed. Extracted from Buy() so the
// randomized buy delay can tier an auction by what it is actually worth WITHOUT
// duplicating this arithmetic. Duplicating it is exactly how the NorgAHValue addon
// drifted a full rarity band out of step with the server -- silently, because both
// numbers looked plausible. One function, two callers, no drift.
//
static uint32 NorgMaxBid(AHBConfig* config, ItemTemplate const* prototype, uint32 stackCount, uint32 botId, bool trace)
{
    if (!prototype || stackCount == 0)
    {
        return 0;
    }

        uint32 basePrice = static_cast<uint32>(config->UseBuyPriceForBuyer ? prototype->BuyPrice : NorgEffectiveBase(config, prototype));
        //
        // (!) EVERY PRODUCT HERE IS 64-BIT ON PURPOSE. In uint32 this arithmetic
        // OVERFLOWS and the wrapped value silently becomes the price. Measured on
        // Flurry Axe: base 74070 x 2500 x 100 = 18,517,500,000, which wraps to
        // 1,337,630,816 and divides down to 133,763 -- so the bot offered 13g for an
        // item worth 148g. It bit the bot-ask cap below, and it bites ANY item whose
        // base is over ~1.7g, which is most gear. The seller path was already uint64,
        // which is why listings looked correct while the BUY side was wrong.
        //
        uint64 bid64 = static_cast<uint64>(basePrice) * stackCount * config->GetBuyerPrice(prototype->Quality);
        // NORG FORK: the SAME premium the seller applied. If these two ever
        // disagree the spread moves, and the spread is the no-arbitrage invariant.
        bid64 = bid64 * TradeGoodsPremium(config, prototype) / 100;
        uint32 maximumBid = (bid64 > 0xFFFFFFFFull) ? 0xFFFFFFFFu : static_cast<uint32>(bid64);

        //
        // NORG FORK: never pay more than a player could pay a VENDOR for the
        // same goods.
        //
        // Without this the buyer is an infinite money printer. BuyPrice is very
        // nearly always 4x SellPrice (measured across ~2,000 vendor items on
        // Norg: 1,052 sit at exactly 4.0, the rest higher), and the bid is
        // SellPrice * multiplier -- so ANY buyer multiplier above 4 makes
        // "buy from vendor, list, let the bot buy it" profitable, repeatably,
        // against unlimited vendor stock. Measured worst case before this fix:
        // Reins of the Grand Ice Mammoth cost 10,000g from a vendor and the bot
        // would bid 37,500g. 900+ vendor items were profitable this way.
        //
        // The blunt alternative is clamping every multiplier to <= 4, but that
        // throws away the entire rarity gradient -- an epic drop no vendor sells
        // can never be arbitraged at any multiplier, so there is no reason to
        // punish it. Capping at vendor cost is what an actual buyer does: nobody
        // pays above retail for something sitting on a shelf.
        //
        // Note this binds ONLY where the exploit exists. For an item whose
        // multiplier * SellPrice already falls below BuyPrice the cap is inert,
        // which is every non-vendor item and most low-quality vendor stock.
        //
        if (prototype->BuyPrice > 0 && config->NpcItems.find(prototype->ItemId) != config->NpcItems.end())
        {
            uint32 vendorCost = static_cast<uint32>(prototype->BuyPrice) * stackCount;

            if (maximumBid > vendorCost)
            {
                if (trace)
                {
                    LOG_INFO("module", "AHBot [{}]: vendor cap on item {}: bid {} -> {}", botId, prototype->ItemId, maximumBid, vendorCost);
                }

                maximumBid = vendorCost;
            }
        }

        //
        // NORG FORK: never pay more than the item can be bought FROM THE BOT for.
        //
        // The vendor cap above closed "buy from a vendor, sell to the bot". It cannot
        // see the second loop, because it only fires for items a vendor stocks: the
        // BOT ITSELF is a seller with effectively unlimited stock, and its two price
        // settings were never checked against each other.
        //
        // Measured on Norg 2026-08-20, white quality, house 7:
        //     seller  buyoutPrice = SellPrice * urand(minPriceWhite=150, maxPriceWhite=250) / 100
        //     buyer   maximumBid  = SellPrice * buyerPriceWhite=3
        // so the bot ASKS 1.5x-2.5x and BIDS 3x. The bid sits above the whole asking
        // range, and the auction cut here is only 5% (15% * Rate.Auction.Cut 0.333333),
        // nowhere near the gap. Buy its stock, relist, let it buy back: profit, and it
        // restocks. 492 of the 2,625 white non-vendor listings up at the time were
        // profitable this way; the reported case was Noble's Monocle (34827), bought
        // at 18g against a 33.84g maximum bid.
        //
        // Capping at the bot's MINIMUM ask is what makes it airtight rather than
        // merely unprofitable on average: the exploiter gets to choose which listing
        // to buy, so the average ask is not the relevant number -- the cheapest is.
        // At the cap, buying at that price and selling straight back returns 95% of
        // it, which is a loss.
        //
        // (!) GATED TO ITEMS THE BOT ACTUALLY STOCKS, and that gate is the whole
        // reason this is safe to ship. Applied unconditionally it would also slash
        // what the buyer pays for genuine player loot the bot never sells -- punishing
        // players for a bot-side defect. Same reasoning as the NpcItems gate above.
        //
        if (NorgEffectiveBase(config, prototype) > 0 && BotSellsItem(config, prototype))
        {
            uint64 const botMinAsk64 =
                static_cast<uint64>(NorgEffectiveBase(config, prototype)) * stackCount
                * config->GetMinPrice(prototype->Quality)
                * TradeGoodsPremium(config, prototype) / 100 / 100;
            uint32 const botMinAsk = (botMinAsk64 > 0xFFFFFFFFull) ? 0xFFFFFFFFu : static_cast<uint32>(botMinAsk64);
            if (botMinAsk > 0 && maximumBid > botMinAsk)
            {
                if (trace)
                {
                    LOG_INFO("module", "AHBot [{}]: bot-ask cap on item {}: bid {} -> {}", botId, prototype->ItemId, maximumBid, botMinAsk);
                }

                maximumBid = botMinAsk;
            }
        }

        //
        // NORG FORK: farm cap. Last of the three ceilings, applied after the vendor and
        // bot-ask caps so it can only ever lower the bid further. Scaled by stack size --
        // the cap is gold-per-kill and a stack of N represents N drops.
        //
        {
            auto fc = g_norgFarmCap.find(prototype->ItemId);
            if (fc != g_norgFarmCap.end())
            {
                uint64 const farmCap = uint64(fc->second) * uint64(stackCount);
                if (farmCap > 0 && uint64(maximumBid) > farmCap)
                {
                    if (trace)
                    {
                        LOG_INFO("module", "AHBot [{}]: farm cap on item {}: bid {} -> {}", botId, prototype->ItemId, maximumBid, farmCap);
                    }
                    maximumBid = static_cast<uint32>(farmCap);
                }
            }
        }

    return maximumBid;
}

//
// ===========================================================================
// NORG FORK: RANDOMIZED BUY DELAY
//
// Without it the bot buys a player auction within ONE MINUTE of it appearing.
// Measured 2026-08-21 on a real session: 45 items sold in 54 minutes, 34 of the
// 44 gaps exactly 60-61s, a blue selling BEFORE the whites listed after it. That
// is a vending machine, not a market, and it does two bad things -- it makes
// selling feel weightless, and it denies every other player any chance to buy the
// item, because it is gone before a second person could plausibly see it.
//
// (!) THE DELAY IS TIERED BY WHAT THE ITEM IS WORTH, not by quality. Cheap
// materials clear fast because nobody was ever going to race you for a stack of
// linen and waiting on it just makes farming a chore. Expensive items linger,
// because that is exactly where a human buyer might want to intervene.
//
// (!) THE TWO EXPENSIVE TIERS ARE A FRACTION OF THE AUCTION'S OWN REMAINING TIME,
// NOT AN ABSOLUTE. An absolute delay strands listings: with a 8-24h roll against a
// 12h listing, 75% of them expire unsold and the seller eats the deposit -- and it
// punishes exactly the player who never touched the duration dropdown. A fraction
// of what is LEFT is under the expiry by construction, for any fraction below 1.
//
// (!) ELIGIBILITY IS PERSISTED, NOT RECOMPUTED. Rolling again on every restart
// would re-roll against the REMAINING time each time, so each restart pushes the
// sale later and a server restarted often would starve an auction to expiry.
//
// (!) INELIGIBLE AUCTIONS ARE REMOVED FROM THE CANDIDATE SET, NOT SKIPPED INSIDE
// THE LOOP. The loop takes begin() -- the lowest auction id -- and a `continue`
// still consumes one of the GetBidsPerInterval() slots, so one waiting auction at
// the head of the queue would block every auction behind it. Simulated over 8,000
// trials: naive skip gave a first sale at 130 min and silences up to 136 min,
// filtering first gave 28 min and 51 min for the same rolls.
// ===========================================================================
//

static void NorgEnsureDelayTable()
{
    if (g_norgDelayReady)
    {
        return;
    }

    g_norgDelayReady = true;

    //
    // Created here rather than shipped as a migration because the auction tables
    // live in the CHARACTER database, which this module has no migration path
    // into. Self-healing beats a migration that a fresh deploy can silently miss.
    //
    CharacterDatabase.DirectExecute(
        "CREATE TABLE IF NOT EXISTS mod_ahbot_buy_delay ("
        "  auctionId   INT UNSIGNED NOT NULL PRIMARY KEY,"
        "  eligible_at INT UNSIGNED NOT NULL"
        ") ENGINE=InnoDB DEFAULT CHARSET=utf8mb4");

}

//
// Removes from `candidates` every auction that has not yet served its delay, and
// rolls a delay for any auction seen here for the first time.
//
static void NorgApplyBuyDelay(AHBConfig* config, AuctionHouseObject* ah, std::set<uint32>& candidates, uint32 botId)
{
    if (!g_norgDelayEnabled || candidates.empty())
    {
        return;
    }

    NorgEnsureDelayTable();

    //
    // (!) PRUNE EVERY PASS, not once at startup. A row outlives its auction the moment
    // the auction is bought or expires, and a create-once cleanup leaves them to pile up
    // until the next restart -- which on a long-lived server is never. Only PLAYER
    // auctions ever get a row, so this table is tiny and the delete is cheap.
    //
    CharacterDatabase.Execute(
        "DELETE FROM mod_ahbot_buy_delay WHERE auctionId NOT IN (SELECT id FROM auctionhouse)");

    uint32 const now = static_cast<uint32>(GameTime::GetGameTime().count());

    std::ostringstream idList;
    for (std::set<uint32>::const_iterator i = candidates.begin(); i != candidates.end(); ++i)
    {
        if (i != candidates.begin())
        {
            idList << ',';
        }
        idList << *i;
    }

    std::unordered_map<uint32, uint32> known;
    if (QueryResult r = CharacterDatabase.Query(
            "SELECT auctionId, eligible_at FROM mod_ahbot_buy_delay WHERE auctionId IN ({})", idList.str()))
    {
        do
        {
            Field* f = r->Fetch();
            known[f[0].Get<uint32>()] = f[1].Get<uint32>();
        } while (r->NextRow());
    }

    std::set<uint32> eligible;

    for (uint32 const id : candidates)
    {
        auto it = known.find(id);

        if (it == known.end())
        {
            //
            // First sighting. Tier it by what the bot would actually pay, using the
            // SAME function the buy loop uses so the two can never disagree.
            //
            AuctionEntry* auction = ah ? ah->GetAuction(id) : nullptr;
            if (!auction)
            {
                continue;
            }

            Item* pItem = sAuctionMgr->GetAItem(auction->item_guid);
            ItemTemplate const* prototype = sObjectMgr->GetItemTemplate(auction->item_template);
            if (!pItem || !prototype)
            {
                continue;
            }

            uint32 const worth = NorgMaxBid(config, prototype, pItem->GetCount(), botId, config->TraceBuyer);

            //
            // Remaining life of THIS auction. Every fraction below is taken from
            // what is left, so the eligibility time is always before the expiry.
            //
            uint32 const expire    = static_cast<uint32>(auction->expire_time);
            uint32 const remaining = (expire > now) ? (expire - now) : 0;
            if (remaining == 0)
            {
                continue;
            }

            uint32 delay;

            if (worth < g_norgDelayTierA)
            {
                delay = urand(5, 30) * MINUTE;          // A: materials and trash
            }
            else if (worth < g_norgDelayTierB)
            {
                delay = urand(60, 240) * MINUTE;        // B: ordinary gear
            }
            else if (worth < g_norgDelayTierC)
            {
                delay = remaining * urand(20, 50) / 100;   // C: good gear
            }
            else
            {
                delay = remaining * urand(50, 97) / 100;   // D: chase items
            }

            //
            // (!) The absolute tiers still have to respect the expiry. A 4h roll
            // against an auction with 20 minutes left would strand it.
            //
            uint32 const ceiling = remaining * 3 / 4;
            if (delay > ceiling)
            {
                delay = ceiling;
            }

            uint32 const eligibleAt = now + delay;

            CharacterDatabase.Execute(
                "INSERT INTO mod_ahbot_buy_delay (auctionId, eligible_at) VALUES ({}, {}) "
                "ON DUPLICATE KEY UPDATE eligible_at = VALUES(eligible_at)", id, eligibleAt);

            if (config->TraceBuyer)
            {
                LOG_INFO("module", "AHBot [{}]: delay rolled for auction {} worth {}c -> eligible in {}s",
                         botId, id, worth, delay);
            }

            if (eligibleAt <= now)
            {
                eligible.insert(id);
            }

            continue;
        }

        if (it->second <= now)
        {
            eligible.insert(id);
        }
    }

    candidates.swap(eligible);
}

uint32 AuctionHouseBot::getElement(std::vector<uint32> const& pool, int index, uint32 botId, uint32 maxDup, AuctionHouseObject* auctionHouse)
{
    if (pool.empty() || index < 0 || static_cast<size_t>(index) >= pool.size())
    {
        return 0;
    }

    uint32 itemId = pool[index];

    if (maxDup > 0)
    {
        uint32 noStacks = 0;

        for (AuctionHouseObject::AuctionEntryMap::const_iterator itr = auctionHouse->GetAuctionsBegin(); itr != auctionHouse->GetAuctionsEnd(); ++itr)
        {
            AuctionEntry* Aentry = itr->second;

            if (Aentry->owner.GetCounter() == botId)
            {
                if (itemId == Aentry->item_template)
                {
                    noStacks++;
                }
            }
        }

        if (noStacks >= maxDup)
        {
            return 0;
        }
    }

    return itemId;
}

uint32 AuctionHouseBot::getStackCount(AHBConfig* config, uint32 max, uint32 quality)
{
    if (max == 1)
    {
        return 1;
    }

    //
    // NORG FORK: a full stack is LIKELY, not guaranteed, and gets less likely as
    // rarity rises.
    //
    // Upstream picks urand(1, max), so a cloth listing is a uniform random 1..20
    // and the house fills with odd part-stacks a buyer has to combine by hand.
    // But forcing EVERY listing to a full stack is just as wrong in the other
    // direction: a real auction house is mostly full stacks of cheap mats and
    // only rarely a full stack of something expensive, because nobody farms
    // twenty of a rare reagent before listing it.
    //
    // So roll a per-quality chance. When the roll fails we fall through to the
    // DIVISIBLE path below rather than pure random, because players list 5, 10
    // or 15 cloth -- never 13.
    //
    uint32 chance = config->GetFullStackChance(quality);
    if (chance > 0 && urand(1, 100) <= chance)
    {
        return max;
    }

    // Roll failed: fall through to upstream's behaviour below -- a partial
    // stack is simply whatever the seller happened to have, so plain random
    // models it fine. (DivisibleStacks still applies if it is switched on.)


    //
    // Organize the stacks in a pseudo random way
    //

    if (config->DivisibleStacks)
    {
        uint32 ret = 0;

        if (max % 5 == 0) // 5, 10, 15, 20
        {
            ret = urand(1, 4) * 5;
        }

        if (max % 4 == 0) // 4, 8, 12, 16
        {
            ret = urand(1, 4) * 4;
        }

        if (max % 3 == 0) // 3, 6, 9, 18
        {
            ret = urand(1, 3) * 3;
        }

        if (ret > max)
        {
            ret = max;
        }

        return ret;
    }

    // 
    // Totally random
    // 

    return urand(1, max);
}

uint32 AuctionHouseBot::getElapsedTime(uint32 timeClass)
{
    switch (timeClass)
    {
    case 2:
        return urand(1, 6) * 600;   // SHORT = From 10 to 60 minutes

    case 1:
        return urand(1, 24) * 3600; // MEDIUM = From 1 to 24 hours

    default:
        return urand(24, 72) * 3600; // LONG = From 1 to 3 days
    }
}

uint32 AuctionHouseBot::getNofAuctions(AHBConfig* config, AuctionHouseObject* auctionHouse, ObjectGuid guid)
{
    //
    // All the auctions
    //

    if (!config->ConsiderOnlyBotAuctions)
    {
        return auctionHouse->Getcount();
    }

    //
    // Just the one handled by the bot
    //

    uint32 count = 0;

    for (AuctionHouseObject::AuctionEntryMap::const_iterator itr = auctionHouse->GetAuctionsBegin(); itr != auctionHouse->GetAuctionsEnd(); ++itr)
    {
        AuctionEntry* Aentry = itr->second;

        if (guid == Aentry->owner)
        {
            count++;
        }
    }

    return count;
}

// =============================================================================
// This routine performs the bidding/buyout operations for the bot
// =============================================================================

void AuctionHouseBot::Buy(Player* AHBplayer, AHBConfig* config, WorldSession* session)
{
    //
    // Check if disabled
    //

    if (!config->AHBBuyer)
    {
        return;
    }

    //
    // Retrieve items not owned by the bot and not bought/bidded on by the bot
    //

    QueryResult ahContentQueryResult = CharacterDatabase.Query("SELECT id FROM auctionhouse WHERE houseid={} AND itemowner<>{} AND buyguid<>{}", config->GetAHID(), _id, _id);

    if (!ahContentQueryResult)
    {
        return;
    }

    if (ahContentQueryResult->GetRowCount() == 0)
    {
        return;
    }

    if (config->DebugOutBuyer)
    {
        LOG_INFO("module", "AHBot [{}]: Performing Buy operations for AH={} nbOfAuctions={}", _id, config->GetAHID(), ahContentQueryResult->GetRowCount());
    }

    //
    // Fetches content of selected AH to look for possible bids
    //

    AuctionHouseObject* auctionHouseObject = sAuctionMgr->GetAuctionsMap(config->GetAHFID());
    std::set<uint32> auctionsGuidsToConsider;

    do
    {
        uint32 autionGuid = ahContentQueryResult->Fetch()->Get<uint32>();
        auctionsGuidsToConsider.insert(autionGuid);
    } while (ahContentQueryResult->NextRow());

    //
    // If it's not possible to bid stop here
    //

    if (auctionsGuidsToConsider.empty())
    {
        if (config->DebugOutBuyer)
        {
            LOG_INFO("module", "AHBot [{}]: no auctions to bid on has been recovered", _id);
        }

        return;
    }

    //
    // NORG FORK: hold back auctions that have not served their randomized delay.
    // Done HERE, before the loop, because the loop consumes a bid slot even on a
    // continue -- skipping inside it would let one waiting auction at the head of
    // the queue block everything behind it.
    //
    NorgApplyBuyDelay(config, auctionHouseObject, auctionsGuidsToConsider, _id);

    if (auctionsGuidsToConsider.empty())
    {
        if (config->TraceBuyer)
        {
            LOG_INFO("module", "AHBot [{}]: every candidate auction is still serving its delay", _id);
        }

        return;
    }

    //
    // Perform the operation for a maximum amount of bids attempts configured
    //

    if (config->TraceBuyer)
    {
        LOG_INFO("module", "AHBot [{}]: Considering {} auctions per interval to bid on.", _id, config->GetBidsPerInterval());
    }

    //
    // (!) THE BUDGET COUNTS PURCHASES, NOT ATTEMPTS. Upstream ran this as a plain
    // for-loop over GetBidsPerInterval(), so every `continue` in the body -- and there
    // are five: auction not in memory, bot-owned, item missing, excluded item class,
    // and priced above what the bot will pay -- consumed one of the interval's slots.
    //
    // With the default of ONE bid per interval that means a single auction the bot
    // will not buy, sitting at the head of the queue, yields ZERO purchases that
    // minute. And because the candidate set is rebuilt from the database every cycle,
    // the same auction is back at the head the next minute, and the next: it blocks
    // every other player's listing PERMANENTLY, not briefly. Seen live 2026-08-21,
    // where one hand-priced auction stalled the whole queue.
    //
    // Raising GetBidsPerInterval() only raises the bar to that many blockers, and
    // speeds up buying, which works against the randomized delay. Counting real
    // purchases costs nothing instead: the candidate set holds PLAYER auctions only,
    // so walking all of it is a handful of entries, not the ten thousand the bot lists.
    //
    uint32 purchases = 0;

    while (purchases < config->GetBidsPerInterval())
    {
        if (auctionsGuidsToConsider.empty()) {
            return;
        }

        std::set<uint32>::iterator it = auctionsGuidsToConsider.begin();
        std::advance(it, 0);
        uint32 auctionID = *it;
        AuctionEntry* auction = auctionHouseObject->GetAuction(auctionID);
        
        //
        // Prevent to bid again on the same auction
        //
        auctionsGuidsToConsider.erase(it);

        if (!auction)
        {
            if (config->DebugOutBuyer)
            {
                LOG_ERROR("module", "AHBot [{}]: Auction id: {} Possible entry to buy/bid from AH pool is invalid, this should not happen, moving on next auciton", _id, auctionID);
            }
            continue;
        }

        //
        // Prevent from buying items from the other bots
        //

        if (gBotsId.find(auction->owner.GetCounter()) != gBotsId.end())
        {
            continue;
        }

        //
        // Get the item information
        //

        Item* pItem = sAuctionMgr->GetAItem(auction->item_guid);

        if (!pItem)
        {
            if (config->DebugOutBuyer)
            {
                LOG_ERROR("module", "AHBot [{}]: item {} doesn't exist, perhaps bought already?", _id, auction->item_guid.ToString());
            }

            continue;
        }

        //
        // Get the item prototype
        //

        ItemTemplate const* prototype = sObjectMgr->GetItemTemplate(auction->item_template);


        //
        // Determine current price.
        //

        uint32 currentPrice = static_cast<uint32>(auction->bid ? auction->bid : auction->startbid);

        //
        // Determine maximum bid and skip auctions with too high a currentPrice.
        //

        uint32 maximumBid = NorgMaxBid(config, prototype, pItem->GetCount(), _id, config->TraceBuyer);

        if (config->TraceBuyer)
        {
            LOG_INFO("module", "-------------------------------------------------");
            LOG_INFO("module", "AHBot [{}]: Info for Auction #{}:", _id, auction->Id);
            LOG_INFO("module", "AHBot [{}]: AuctionHouse: {}", _id, auction->GetHouseId());
            LOG_INFO("module", "AHBot [{}]: Owner: {}", _id, auction->owner.ToString());
            LOG_INFO("module", "AHBot [{}]: Bidder: {}", _id, auction->bidder.ToString());
            LOG_INFO("module", "AHBot [{}]: Starting Bid: {}", _id, auction->startbid);
            LOG_INFO("module", "AHBot [{}]: Current Bid: {}", _id, currentPrice);
            LOG_INFO("module", "AHBot [{}]: Buyout: {}", _id, auction->buyout);
            LOG_INFO("module", "AHBot [{}]: Deposit: {}", _id, auction->deposit);
            LOG_INFO("module", "AHBot [{}]: Expire Time: {}", _id, uint32(auction->expire_time));
            LOG_INFO("module", "AHBot [{}]: Bid Max: {}", _id, maximumBid);
            LOG_INFO("module", "AHBot [{}]: Item GUID: {}", _id, auction->item_guid.ToString());
            LOG_INFO("module", "AHBot [{}]: Item Template: {}", _id, auction->item_template);
            LOG_INFO("module", "AHBot [{}]: Item ID: {}", _id, prototype->ItemId);
            LOG_INFO("module", "AHBot [{}]: Buy Price: {}", _id, prototype->BuyPrice);
            LOG_INFO("module", "AHBot [{}]: Sell Price: {}", _id, prototype->SellPrice);
            LOG_INFO("module", "AHBot [{}]: Bonding: {}", _id, prototype->Bonding);
            LOG_INFO("module", "AHBot [{}]: Quality: {}", _id, prototype->Quality);
            LOG_INFO("module", "AHBot [{}]: Item Level: {}", _id, prototype->ItemLevel);
            LOG_INFO("module", "AHBot [{}]: Ammo Type: {}", _id, prototype->AmmoType);
            LOG_INFO("module", "-------------------------------------------------");
        }

        if (currentPrice > maximumBid)
        {
            if (config->TraceBuyer)
            {
                LOG_INFO("module", "AHBot [{}]: Current price too high, skipped.", _id);
            }
            continue;
        }

        
        //
        // Recalculate the bid depending on the type of the item
        //

        switch (prototype->Class)
        {
        //
        // (!) NORG FORK: ITEM_CLASS_PROJECTILE WAS HERE AND IS DELIBERATELY GONE.
        // Upstream lumps ammo in with the obsolete GENERIC/MONEY/PERMANENT classes, forcing
        // maximumBid to 0, so the bot NEVER bid on ammo and every stack a player listed was
        // GUARANTEED to expire and eat the deposit. Measured 2026-08-21: two Mithril
        // Gyro-Shot auctions expired unsold while three other items from the same seller
        // sold within three minutes. Ammo is a normal tradeable class and carries no
        // arbitrage risk -- SellPrice is trivial against BuyPrice (Frostbite Bullets draw a
        // 9c bid against a 3000c vendor price) and vendor-stocked ammo is capped by the
        // NpcItems vendor cap regardless. Do not re-add it.
        //
        case ITEM_CLASS_GENERIC:
            maximumBid = 0;
            break;
        case ITEM_CLASS_MONEY:
            maximumBid = 0;
            break;
        case ITEM_CLASS_PERMANENT:
            maximumBid = 0;
            break;
        default:
            break;
        }

        //
        //  Make sure to skip the auction if maximum bid is 0.
        //

        if (maximumBid == 0)
        {
            if (config->TraceBuyer)
            {
                LOG_INFO("module", "AHBot [{}]: Maximum bid value for item class {} is 0, skipped.", _id, prototype->Class);
            }
            continue;
        }

        //
        // Calculate our bid
        //

        double bidRate = static_cast<double>(urand(1, 100)) / 100;
        double bidValue = currentPrice + ((maximumBid - currentPrice) * bidRate);
        uint32 bidPrice = static_cast<uint32>(bidValue);


        //
        // Check our bid is high enough to be valid. If not, correct it to minimum.
        //
        uint32 minimumOutbid = auction->GetAuctionOutBid();
        if ((currentPrice + minimumOutbid) > bidPrice)
        {
            bidPrice = static_cast<uint32>(currentPrice + minimumOutbid);
        }

        if (bidPrice > maximumBid)
        {
            if (config->TraceBuyer)
            {
                LOG_INFO("module", "AHBot [{}]: Bid was above bidMax for item={} AH={}", _id, auction->item_guid.ToString(), config->GetAHID());
            }
            bidPrice = static_cast<uint32>(maximumBid);
        }

        if (config->DebugOutBuyer)
        {
            LOG_INFO("module", "-------------------------------------------------");
            LOG_INFO("module", "AHBot [{}]: Bid Rate: {}", _id, bidRate);
            LOG_INFO("module", "AHBot [{}]: Bid Value: {}", _id, bidValue);
            LOG_INFO("module", "AHBot [{}]: Bid Price: {}", _id, bidPrice);
            LOG_INFO("module", "AHBot [{}]: Minimum Outbid: {}", _id, minimumOutbid);
            LOG_INFO("module", "-------------------------------------------------");
        }
           

        //
        // Check whether we do normal bid, or buyout
        //

        if ((bidPrice < auction->buyout) || (auction->buyout == 0))
        {
            //
            // Return money to last bidder.
            //
        
            if (auction->bidder)
            {
                if (auction->bidder != AHBplayer->GetGUID())
                {
                    //
                    // Mail to last bidder and return their money
                    //
        
                    auto trans = CharacterDatabase.BeginTransaction();        
                    sAuctionMgr->SendAuctionOutbiddedMail(auction, bidPrice, session->GetPlayer(), trans);
                    CharacterDatabase.CommitTransaction(trans);
                }
            }
        
            auction->bidder = AHBplayer->GetGUID();
            auction->bid = bidPrice;

            sAuctionMgr->GetAuctionHouseSearcher()->UpdateBid(auction);
        
            //
            // update/save the auction into database
            //
            CharacterDatabase.Execute("UPDATE auctionhouse SET buyguid = '{}', lastbid = '{}' WHERE id = '{}'", auction->bidder.GetCounter(), auction->bid, auction->Id);

            if (config->TraceBuyer)
            {
                LOG_INFO("module", "AHBot [{}]: New bid, itemid={}, ah={}, auctionId={} item={}, start={}, current={}, buyout={}", _id, prototype->ItemId, auction->GetHouseId(), auction->Id, auction->item_template, auction->startbid, currentPrice, auction->buyout);
            }            
        }
        else
        {
            //
            // Perform the buyout
            //

            auto trans = CharacterDatabase.BeginTransaction();

            if ((auction->bidder) && (AHBplayer->GetGUID() != auction->bidder))
            {
                //
                //  Mail to last bidder and return their money
                //

                sAuctionMgr->SendAuctionOutbiddedMail(auction, auction->buyout, session->GetPlayer(), trans);
            }

            auction->bidder = AHBplayer->GetGUID();
            auction->bid = auction->buyout;

            // 
            // Send mails to buyer & seller
            // 

            sAuctionMgr->SendAuctionSuccessfulMail(auction, trans);
            sAuctionMgr->SendAuctionWonMail(auction, trans);

            // 
            // Removes any trace of the item
            // 

            ScriptMgr::instance()->OnAuctionSuccessful(auctionHouseObject, auction);
            auction->DeleteFromDB(trans);
            sAuctionMgr->RemoveAItem(auction->item_guid);
            auctionHouseObject->RemoveAuction(auction);


            CharacterDatabase.CommitTransaction(trans);

            if (config->TraceBuyer)
            {
                LOG_INFO("module", "AHBot [{}]: Bought , itemid={}, ah={}, item={}, start={}, current={}, buyout={}", _id, prototype->ItemId, AuctionHouseId(auction->GetHouseId()), auction->item_template, auction->startbid, currentPrice, auction->buyout);
            }
        }

        //
        // Only a real bid or buyout spends the interval budget. Reaching here means
        // one of the two branches above ran; every skip took a `continue` and never
        // gets this far, which is the whole point.
        //
        ++purchases;
    }
}

// =============================================================================
// This routine performs the selling operations for the bot
// =============================================================================

void AuctionHouseBot::Sell(Player* AHBplayer, AHBConfig* config)
{
    // 
    // Check if disabled
    // 

    if (!config->AHBSeller)
    {
        return;
    }

    // 
    // Check the given limits
    // 

    uint32 minTotalItems = config->GetMinItems();
    uint32 maxTotalItems = config->GetMaxItems();

    if (maxTotalItems == 0)
    {
        return;
    }

    // 
    // Retrieve the auction house situation
    // 

    AuctionHouseEntry const* ahEntry = sAuctionMgr->GetAuctionHouseEntryFromFactionTemplate(config->GetAHFID());

    if (!ahEntry)
    {
        return;
    }

    AuctionHouseObject* auctionHouse = sAuctionMgr->GetAuctionsMap(config->GetAHFID());

    if (!auctionHouse)
    {
        return;
    }

    // don't mess with the AH update let server do it.
    //auctionHouseObject->Update();

    // 
    // Check if we are clear to proceed
    // 

    bool aboveMin = false;
    bool aboveMax = false;
    uint32 nbOfAuctions = getNofAuctions(config, auctionHouse, AHBplayer->GetGUID());
    uint32 nbItemsToSellThisCycle = 0;

    if (nbOfAuctions >= minTotalItems)
    {
        aboveMin = true;

        if (config->DebugOutSeller)
        {
            LOG_TRACE("module", "AHBot [{}]: Auctions above minimum", _id);
        }
    }

    if (nbOfAuctions >= maxTotalItems)
    {
        aboveMax = true;

        if (config->DebugOutSeller)
        {
            LOG_TRACE("module", "AHBot [{}]: Auctions at or above maximum", _id);
        }

        return;
    }

    if ((maxTotalItems - nbOfAuctions) >= config->ItemsPerCycle)
    {
        nbItemsToSellThisCycle = config->ItemsPerCycle;
    }
    else
    {
        nbItemsToSellThisCycle = (maxTotalItems - nbOfAuctions);
    }

    // 
    // Retrieve the configuration for this run
    // 

    uint32 maxGreyTG   = config->GetMaximum(AHB_GREY_TG);
    uint32 maxWhiteTG  = config->GetMaximum(AHB_WHITE_TG);
    uint32 maxGreenTG  = config->GetMaximum(AHB_GREEN_TG);
    uint32 maxBlueTG   = config->GetMaximum(AHB_BLUE_TG);
    uint32 maxPurpleTG = config->GetMaximum(AHB_PURPLE_TG);
    uint32 maxOrangeTG = config->GetMaximum(AHB_ORANGE_TG);
    uint32 maxYellowTG = config->GetMaximum(AHB_YELLOW_TG);

    uint32 maxGreyI    = config->GetMaximum(AHB_GREY_I);
    uint32 maxWhiteI   = config->GetMaximum(AHB_WHITE_I);
    uint32 maxGreenI   = config->GetMaximum(AHB_GREEN_I);
    uint32 maxBlueI    = config->GetMaximum(AHB_BLUE_I);
    uint32 maxPurpleI  = config->GetMaximum(AHB_PURPLE_I);
    uint32 maxOrangeI  = config->GetMaximum(AHB_ORANGE_I);
    uint32 maxYellowI  = config->GetMaximum(AHB_YELLOW_I);

    uint32 currentGreyTG    = config->GetItemCounts(AHB_GREY_TG);
    uint32 currentWhiteTG   = config->GetItemCounts(AHB_WHITE_TG);
    uint32 currentGreenTG   = config->GetItemCounts(AHB_GREEN_TG);
    uint32 currentBlueTG    = config->GetItemCounts(AHB_BLUE_TG);
    uint32 currentPurpleTG  = config->GetItemCounts(AHB_PURPLE_TG);
    uint32 currentOrangeTG  = config->GetItemCounts(AHB_ORANGE_TG);
    uint32 currentYellowTG  = config->GetItemCounts(AHB_YELLOW_TG);

    uint32 currentGreyItems     = config->GetItemCounts(AHB_GREY_I);
    uint32 currentWhiteItems    = config->GetItemCounts(AHB_WHITE_I);
    uint32 currentGreenItems    = config->GetItemCounts(AHB_GREEN_I);
    uint32 currentBlueItems     = config->GetItemCounts(AHB_BLUE_I);
    uint32 currentPurpleItems   = config->GetItemCounts(AHB_PURPLE_I);
    uint32 currentOrangeItems   = config->GetItemCounts(AHB_ORANGE_I);
    uint32 currentYellowItems   = config->GetItemCounts(AHB_YELLOW_I);

    //
    // Loop variables
    //

    uint32 nbSold    = 0; // Tracing counter
    uint32 binEmpty  = 0; // Tracing counter
    uint32 noNeed    = 0; // Tracing counter
    uint32 tooMany   = 0; // Tracing counter
    uint32 loopBrk   = 0; // Tracing counter
    uint32 err       = 0; // Tracing counter

    for (uint32 cnt = 1; cnt <= nbItemsToSellThisCycle; cnt++)
    {
        uint32 itemTypeSelectedToSell = 0;
        uint32 itemID = 0;
        uint32 loopbreaker = 0;

        //
        // Select, in rarity order, a new random item
        //

        while (itemID == 0 && loopbreaker <= AUCTION_HOUSE_BOT_LOOP_BREAKER)
        {
            loopbreaker++;

            // Poor

            if ((config->GreyItemsWeighted.size() > 0) && (currentGreyItems < maxGreyI))
            {
                itemTypeSelectedToSell = AHB_GREY_I;
                itemID = getElement(config->GreyItemsWeighted, urand(0, config->GreyItemsWeighted.size() - 1), _id, config->DuplicatesCount, auctionHouse);
            }

            if (itemID == 0 && (config->GreyTradeGoodsWeighted.size() > 0) && (currentGreyTG < maxGreyTG))
            {
                itemTypeSelectedToSell = AHB_GREY_TG;
                itemID = getElement(config->GreyTradeGoodsWeighted, urand(0, config->GreyTradeGoodsWeighted.size() - 1), _id, config->DuplicatesCount, auctionHouse);
            }

            // Normal

            if (itemID == 0 && (config->WhiteItemsWeighted.size() > 0) && (currentWhiteItems < maxWhiteI))
            {
                itemTypeSelectedToSell = AHB_WHITE_I;
                itemID = getElement(config->WhiteItemsWeighted, urand(0, config->WhiteItemsWeighted.size() - 1), _id, config->DuplicatesCount, auctionHouse);
            }

            if (itemID == 0 && (config->WhiteTradeGoodsWeighted.size() > 0) && (currentWhiteTG < maxWhiteTG))
            {
                itemTypeSelectedToSell = AHB_WHITE_TG;
                itemID = getElement(config->WhiteTradeGoodsWeighted, urand(0, config->WhiteTradeGoodsWeighted.size() - 1), _id, config->DuplicatesCount, auctionHouse);
            }

            // Uncommon

            if (itemID == 0 && (config->GreenItemsWeighted.size() > 0) && (currentGreenItems < maxGreenI))
            {
                itemTypeSelectedToSell = AHB_GREEN_I;
                itemID = getElement(config->GreenItemsWeighted, urand(0, config->GreenItemsWeighted.size() - 1), _id, config->DuplicatesCount, auctionHouse);
            }

            if (itemID == 0 && (config->GreenTradeGoodsWeighted.size() > 0) && (currentGreenTG < maxGreenTG))
            {
                itemTypeSelectedToSell = AHB_GREEN_TG;
                itemID = getElement(config->GreenTradeGoodsWeighted, urand(0, config->GreenTradeGoodsWeighted.size() - 1), _id, config->DuplicatesCount, auctionHouse);
            }

            // Rare

            if (itemID == 0 && (config->BlueItemsWeighted.size() > 0) && (currentBlueItems < maxBlueI))
            {
                itemTypeSelectedToSell = AHB_BLUE_I;
                itemID = getElement(config->BlueItemsWeighted, urand(0, config->BlueItemsWeighted.size() - 1), _id, config->DuplicatesCount, auctionHouse);
            }

            if (itemID == 0 && (config->BlueTradeGoodsWeighted.size() > 0) && (currentBlueTG < maxBlueTG))
            {
                itemTypeSelectedToSell = AHB_BLUE_TG;
                itemID = getElement(config->BlueTradeGoodsWeighted, urand(0, config->BlueTradeGoodsWeighted.size() - 1), _id, config->DuplicatesCount, auctionHouse);
            }

            // Epic

            if (itemID == 0 && (config->PurpleItemsWeighted.size() > 0) && (currentPurpleItems < maxPurpleI))
            {
                itemTypeSelectedToSell = AHB_PURPLE_I;
                itemID = getElement(config->PurpleItemsWeighted, urand(0, config->PurpleItemsWeighted.size() - 1), _id, config->DuplicatesCount, auctionHouse);
            }

            if (itemID == 0 && (config->PurpleTradeGoodsWeighted.size() > 0) && (currentPurpleTG < maxPurpleTG))
            {
                itemTypeSelectedToSell = AHB_PURPLE_TG;
                itemID = getElement(config->PurpleTradeGoodsWeighted, urand(0, config->PurpleTradeGoodsWeighted.size() - 1), _id, config->DuplicatesCount, auctionHouse);
            }

            // Legendary

            if (itemID == 0 && (config->OrangeItemsWeighted.size() > 0) && (currentOrangeItems < maxOrangeI))
            {
                itemTypeSelectedToSell = AHB_ORANGE_I;
                itemID = getElement(config->OrangeItemsWeighted, urand(0, config->OrangeItemsWeighted.size() - 1), _id, config->DuplicatesCount, auctionHouse);
            }

            if (itemID == 0 && (config->OrangeTradeGoodsWeighted.size() > 0) && (currentOrangeTG < maxOrangeTG))
            {
                itemTypeSelectedToSell = AHB_ORANGE_TG;
                itemID = getElement(config->OrangeTradeGoodsWeighted, urand(0, config->OrangeTradeGoodsWeighted.size() - 1), _id, config->DuplicatesCount, auctionHouse);
            }

            // Artifact

            if (itemID == 0 && (config->YellowItemsWeighted.size() > 0) && (currentYellowItems < maxYellowI))
            {
                itemTypeSelectedToSell = AHB_YELLOW_I;
                itemID = getElement(config->YellowItemsWeighted, urand(0, config->YellowItemsWeighted.size() - 1), _id, config->DuplicatesCount, auctionHouse);
            }

            if (itemID == 0 && (config->YellowTradeGoodsWeighted.size() > 0) && (currentYellowTG < maxYellowTG))
            {
                itemTypeSelectedToSell = AHB_YELLOW_TG;
                itemID = getElement(config->YellowTradeGoodsWeighted, urand(0, config->YellowTradeGoodsWeighted.size() - 1), _id, config->DuplicatesCount, auctionHouse);
            }

            if (itemID == 0)
            {
                binEmpty++;
            
                if (config->DebugOutSeller)
                {
                    LOG_ERROR("module", "AHBot [{}]: No item could be selected from the bins", _id);
                }
            
                break;
            }
        }

        if (itemID == 0 || loopbreaker > AUCTION_HOUSE_BOT_LOOP_BREAKER)
        {
            loopBrk++;
            continue;
        }

        // 
        // Retrieve information about the selected item
        // 

        ItemTemplate const* prototype = sObjectMgr->GetItemTemplate(itemID);

        if (prototype == NULL)
        {
            err++;

            if (config->DebugOutSeller)
            {
                LOG_ERROR("module", "AHBot [{}]: could not get prototype of item {}", _id, itemID);
            }

            continue;
        }

        Item* item = Item::CreateItem(itemID, 1, AHBplayer);

        if (item == NULL)
        {
            err++;

            if (config->DebugOutSeller)
            {
                LOG_ERROR("module", "AHBot [{}]: could not create item from prototype {}", _id, itemID);
            }

            continue;
        }

        // 
        // Start interacting with the item by adding a random property
        // 

        item->AddToUpdateQueueOf(AHBplayer);

        uint32 randomPropertyId = Item::GenerateItemRandomPropertyId(itemID);

        if (randomPropertyId != 0)
        {
            item->SetItemRandomProperties(randomPropertyId);
        }

        if (prototype->Quality > AHB_MAX_QUALITY)
        {
            err++;

            if (config->DebugOutSeller)
            {
                LOG_ERROR("module", "AHBot [{}]: Quality {} TOO HIGH for item {}", _id, prototype->Quality, itemID);
            }

            item->RemoveFromUpdateQueueOf(AHBplayer);
            continue;
        }

        // 
        // Determine the price
        // 

        uint64 buyoutPrice = 0;
        uint64 bidPrice = 0;
        uint32 stackCount = 1;

        if (config->SellAtMarketPrice)
        {
            buyoutPrice = config->GetItemPrice(itemID);
        }

        if (buyoutPrice == 0)
        {
            if (config->UseBuyPriceForSeller)
            {
                buyoutPrice = prototype->BuyPrice;
            }
            else
            {
                buyoutPrice = NorgEffectiveBase(config, prototype);
            }
        }

        buyoutPrice = buyoutPrice * urand(config->GetMinPrice(prototype->Quality), config->GetMaxPrice(prototype->Quality));
        // NORG FORK: a farmed material lists above trash of the same colour.
        buyoutPrice = buyoutPrice * TradeGoodsPremium(config, prototype) / 100;
        buyoutPrice = buyoutPrice / 100;

        bidPrice    = buyoutPrice * urand(config->GetMinBidPrice(prototype->Quality), config->GetMaxBidPrice(prototype->Quality));
        bidPrice    = bidPrice / 100;

        // 
        // Determine the stack size
        // 

        if (config->GetMaxStack(prototype->Quality) > 1 && item->GetMaxStackCount() > 1)
        {
            stackCount = minValue(getStackCount(config, item->GetMaxStackCount(), prototype->Quality), config->GetMaxStack(prototype->Quality));
        }
        else if (config->GetMaxStack(prototype->Quality) == 0 && item->GetMaxStackCount() > 1)
        {
            stackCount = getStackCount(config, item->GetMaxStackCount(), prototype->Quality);
        }
        else
        {
            stackCount = 1;
        }

        item->SetCount(stackCount);

        // 
        // Determine the auction time
        // 

        uint32 elapsingTime = getElapsedTime(config->ElapsingTimeClass);

        // 
        // Determine the deposit
        // 

        uint32 deposit = sAuctionMgr->GetAuctionDeposit(ahEntry, elapsingTime, item, stackCount);

        // 
        // Perform the auction
        // 

        auto trans = CharacterDatabase.BeginTransaction();

        AuctionEntry* auctionEntry      = new AuctionEntry();
        auctionEntry->Id                = sObjectMgr->GenerateAuctionID();
        auctionEntry->houseId           = AuctionHouseId(config->GetAHID());
        auctionEntry->item_guid         = item->GetGUID();
        auctionEntry->item_template     = item->GetEntry();
        auctionEntry->itemCount         = item->GetCount();
        auctionEntry->owner             = AHBplayer->GetGUID();
        auctionEntry->startbid          = bidPrice * stackCount;
        auctionEntry->buyout            = buyoutPrice * stackCount;
        auctionEntry->bid               = 0;
        auctionEntry->deposit           = deposit;
        auctionEntry->expire_time       = (time_t)elapsingTime + time(NULL);
        auctionEntry->auctionHouseEntry = ahEntry;

        item->SaveToDB(trans);
        item->RemoveFromUpdateQueueOf(AHBplayer);
        sAuctionMgr->AddAItem(item);
        auctionHouse->AddAuction(auctionEntry);
        auctionEntry->SaveToDB(trans);

        CharacterDatabase.CommitTransaction(trans);

        // 
        // Increments the number of items presents in the auction
        // 

        // todo: reread config for actual values, maybe an array to not rely on local count that could potentially be mismatched from config.
        // config is updated from callback received after auctionHouseObject->AddAuction(auctionEntry);
        // or maybe reparse the server actual value each update cycle, would need profiling.
        switch (itemTypeSelectedToSell)
        {
        case AHB_GREY_I:
            ++currentGreyItems;
            break;

        case AHB_WHITE_I:
            ++currentWhiteItems;
            break;

        case AHB_GREEN_I:
            ++currentGreenItems;
            break;

        case AHB_BLUE_I:
            ++currentBlueItems;
            break;

        case AHB_PURPLE_I:
            ++currentPurpleItems;
            break;

        case AHB_ORANGE_I:
            ++currentOrangeItems;
            break;

        case AHB_YELLOW_I:
            ++currentYellowItems;
            break;

        case AHB_GREY_TG:
            ++currentGreyTG;
            break;

        case AHB_WHITE_TG:
            ++currentWhiteTG;
            break;

        case AHB_GREEN_TG:
            ++currentGreenTG;
            break;

        case AHB_BLUE_TG:
            ++currentBlueTG;
            break;

        case AHB_PURPLE_TG:
            ++currentPurpleTG;
            break;

        case AHB_ORANGE_TG:
            ++currentOrangeTG;
            break;

        case AHB_YELLOW_TG:
            ++currentYellowTG;
            break;

        default:
            break;
        }

        nbSold++;

        if (config->TraceSeller)
        {
            LOG_INFO("module", "AHBot [{}]: New stack ah={}, id={}, stack={}, bid={}, buyout={}", _id, config->GetAHID(), itemID, stackCount, auctionEntry->startbid, auctionEntry->buyout);
        }
    }

    if (config->TraceSeller)
    {
        LOG_INFO("module", "AHBot [{}]: auctionhouse {}, req={}, sold={}, aboveMin={}, aboveMax={}, loopBrk={}, noNeed={}, tooMany={}, binEmpty={}, err={}", _id, config->GetAHID(), nbItemsToSellThisCycle, nbSold, aboveMin, aboveMax, loopBrk, noNeed, tooMany, binEmpty, err);
    }
}

// =============================================================================
// Perform an update cycle
// =============================================================================

void AuctionHouseBot::Update()
{
    time_t _newrun = time(NULL);

    //
    // If no configuration is associated, then stop here
    //

    if (!_allianceConfig && !_hordeConfig && !_neutralConfig)
    {
        return;
    }

    //
    // Preprare for operation
    //

    std::string accountName = "AuctionHouseBot" + std::to_string(_account);

    WorldSession _session(_account, std::move(accountName), 0, nullptr, SEC_PLAYER, sWorld->getIntConfig(CONFIG_EXPANSION), 0, LOCALE_enUS, 0, false, false, 0);

    Player _AHBplayer(&_session);
    _AHBplayer.Initialize(_id);

    ObjectAccessor::AddObject(&_AHBplayer);

    LOG_INFO("module", "AHBot [{}]: Begin Performing Update Cycle", _id);

    //
    // Perform update for the factions markets
    //

    if (!sWorld->getBoolConfig(CONFIG_ALLOW_TWO_SIDE_INTERACTION_AUCTION))
    {
        //
        // Alliance
        //

        if (_allianceConfig)
        {
            if (_allianceConfig->TraceSeller)
            {
                LOG_INFO("module", "AHBot [{}]: Begin Sell for Alliance...", _id);
            }

            Sell(&_AHBplayer, _allianceConfig);

            if (((_newrun - _lastrun_a_sec) >= (_allianceConfig->GetBiddingInterval() * MINUTE)) && (_allianceConfig->GetBidsPerInterval() > 0))
            {
                if (_allianceConfig->TraceBuyer)
                {
                    LOG_INFO("module", "AHBot [{}]: Begin Buy for Alliance...", _id);
                }

                Buy(&_AHBplayer, _allianceConfig, &_session);
                _lastrun_a_sec = _newrun;
            }
        }

        //
        // Horde
        //

        if (_hordeConfig)
        {
            if (_hordeConfig->TraceSeller)
            {
                LOG_INFO("module", "AHBot [{}]: Begin Sell for Horde...", _id);
            }
            Sell(&_AHBplayer, _hordeConfig);

            if (((_newrun - _lastrun_h_sec) >= (_hordeConfig->GetBiddingInterval() * MINUTE)) && (_hordeConfig->GetBidsPerInterval() > 0))
            {
                if (_hordeConfig->TraceBuyer)
                {
                    LOG_INFO("module", "AHBot [{}]: Begin Buy for Horde...", _id);
                }
                Buy(&_AHBplayer, _hordeConfig, &_session);
                _lastrun_h_sec = _newrun;
            }
        }

    }

    //
    // Neutral
    //

    if (_neutralConfig)
    {
        if (_neutralConfig->TraceSeller)
        {
            LOG_INFO("module", "AHBot [{}]: Begin Sell for Neutral...", _id);
        }
        Sell(&_AHBplayer, _neutralConfig);

        if (((_newrun - _lastrun_n_sec) >= (_neutralConfig->GetBiddingInterval() * MINUTE)) && (_neutralConfig->GetBidsPerInterval() > 0))
        {
            if (_neutralConfig->TraceBuyer)
            {
                LOG_INFO("module", "AHBot [{}]: Begin Buy for Neutral...", _id);
            }
            Buy(&_AHBplayer, _neutralConfig, &_session);
            _lastrun_n_sec = _newrun;
        }
    }

    ObjectAccessor::RemoveObject(&_AHBplayer);
}

// =============================================================================
// Execute commands coming from the console
// =============================================================================

void AuctionHouseBot::Commands(AHBotCommand command, uint32 ahMapID, uint32 col, char* args)
{
    //
    // Retrieve the auction house configuration
    //

    AHBConfig *config = NULL;

    switch (ahMapID)
    {
    case 2:
        config = _allianceConfig;
        break;
    case 6:
        config = _hordeConfig;
        break;
    default:
        config = _neutralConfig;
        break;
    }

    //
    // Retrive the item quality
    //

    std::string color;

    switch (col)
    {
    case AHB_GREY:
        color = "grey";
        break;
    case AHB_WHITE:
        color = "white";
        break;
    case AHB_GREEN:
        color = "green";
        break;
    case AHB_BLUE:
        color = "blue";
        break;
    case AHB_PURPLE:
        color = "purple";
        break;
    case AHB_ORANGE:
        color = "orange";
        break;
    case AHB_YELLOW:
        color = "yellow";
        break;
    default:
        break;
    }

    //
    // Perform the command
    //

    switch (command)
    {
    case AHBotCommand::buyer:
    {
        char* param1 = strtok(args, " ");
        uint32 state = (uint32)strtoul(param1, NULL, 0);

        if (state == 0)
        {
            _allianceConfig->AHBBuyer = false;
            _hordeConfig->AHBBuyer    = false;
            _neutralConfig->AHBBuyer  = false;
        }
        else
        {
            _allianceConfig->AHBBuyer = true;
            _hordeConfig->AHBBuyer    = true;
            _neutralConfig->AHBBuyer  = true;
        }

        break;
    }
    case AHBotCommand::seller:
    {
        char* param1 = strtok(args, " ");
        uint32 state = (uint32)strtoul(param1, NULL, 0);

        if (state == 0)
        {
            _allianceConfig->AHBSeller = false;
            _hordeConfig->AHBSeller    = false;
            _neutralConfig->AHBSeller  = false;
        }
        else
        {
            _allianceConfig->AHBSeller = true;
            _hordeConfig->AHBSeller    = true;
            _neutralConfig->AHBSeller  = true;
        }

        break;
    }
    case AHBotCommand::useMarketPrice:
    {
        char* param1 = strtok(args, " ");
        uint32 state = (uint32)strtoul(param1, NULL, 0);

        if (state == 0)
        {
            _allianceConfig->SellAtMarketPrice = false;
            _hordeConfig->SellAtMarketPrice    = false;
            _neutralConfig->SellAtMarketPrice  = false;
        }
        else
        {
            _allianceConfig->SellAtMarketPrice = true;
            _hordeConfig->SellAtMarketPrice    = true;
            _neutralConfig->SellAtMarketPrice  = true;
        }

        break;
    }
    case AHBotCommand::ahexpire:
    {
        AuctionHouseObject* auctionHouse = sAuctionMgr->GetAuctionsMap(config->GetAHFID());

        AuctionHouseObject::AuctionEntryMap::iterator itr;
        itr = auctionHouse->GetAuctionsBegin();

        //
        // Iterate through all the autions and if they belong to the bot, make them expired
        //

        while (itr != auctionHouse->GetAuctionsEnd())
        {
            if (itr->second->owner.GetCounter() == _id)
            {
                // Expired NOW.
                itr->second->expire_time = GameTime::GetGameTime().count();

                uint32 id                = itr->second->Id;
                uint32 expire_time       = itr->second->expire_time;

                CharacterDatabase.Execute("UPDATE auctionhouse SET time = '{}' WHERE id = '{}'", expire_time, id);
            }

            ++itr;
        }

        break;
    }
    case AHBotCommand::minitems:
    {
        char * param1   = strtok(args, " ");
        uint32 minItems = (uint32) strtoul(param1, NULL, 0);

        WorldDatabase.Execute("UPDATE mod_auctionhousebot SET minitems = '{}' WHERE auctionhouse = '{}'", minItems, ahMapID);

        config->SetMinItems(minItems);

        break;
    }
    case AHBotCommand::maxitems:
    {
        char * param1   = strtok(args, " ");
        uint32 maxItems = (uint32) strtoul(param1, NULL, 0);

        WorldDatabase.Execute("UPDATE mod_auctionhousebot SET maxitems = '{}' WHERE auctionhouse = '{}'", maxItems, ahMapID);

        config->SetMaxItems(maxItems);
        config->CalculatePercents();
        break;
    }
    case AHBotCommand::percentages:
    {
        char * param1   = strtok(args, " ");
        char * param2   = strtok(NULL, " ");
        char * param3   = strtok(NULL, " ");
        char * param4   = strtok(NULL, " ");
        char * param5   = strtok(NULL, " ");
        char * param6   = strtok(NULL, " ");
        char * param7   = strtok(NULL, " ");
        char * param8   = strtok(NULL, " ");
        char * param9   = strtok(NULL, " ");
        char * param10  = strtok(NULL, " ");
        char * param11  = strtok(NULL, " ");
        char * param12  = strtok(NULL, " ");
        char * param13  = strtok(NULL, " ");
        char * param14  = strtok(NULL, " ");

        uint32 greytg   = (uint32) strtoul(param1, NULL, 0);
        uint32 whitetg  = (uint32) strtoul(param2, NULL, 0);
        uint32 greentg  = (uint32) strtoul(param3, NULL, 0);
        uint32 bluetg   = (uint32) strtoul(param4, NULL, 0);
        uint32 purpletg = (uint32) strtoul(param5, NULL, 0);
        uint32 orangetg = (uint32) strtoul(param6, NULL, 0);
        uint32 yellowtg = (uint32) strtoul(param7, NULL, 0);
        uint32 greyi    = (uint32) strtoul(param8, NULL, 0);
        uint32 whitei   = (uint32) strtoul(param9, NULL, 0);
        uint32 greeni   = (uint32) strtoul(param10, NULL, 0);
        uint32 bluei    = (uint32) strtoul(param11, NULL, 0);
        uint32 purplei  = (uint32) strtoul(param12, NULL, 0);
        uint32 orangei  = (uint32) strtoul(param13, NULL, 0);
        uint32 yellowi  = (uint32) strtoul(param14, NULL, 0);

        //
        // Setup the percentage in the configuration first, so validity test can be performed
        //

        config->SetPercentages(greytg, whitetg, greentg, bluetg, purpletg, orangetg, yellowtg, greyi, whitei, greeni, bluei, purplei, orangei, yellowi);

        //
        // Save the results into the database (after the tests)
        //

        auto trans = WorldDatabase.BeginTransaction();

        trans->Append("UPDATE mod_auctionhousebot SET percentgreytradegoods   = '{}' WHERE auctionhouse = '{}'", config->GetPercentages(AHB_GREY_TG)  , ahMapID);
        trans->Append("UPDATE mod_auctionhousebot SET percentwhitetradegoods  = '{}' WHERE auctionhouse = '{}'", config->GetPercentages(AHB_WHITE_TG) , ahMapID);
        trans->Append("UPDATE mod_auctionhousebot SET percentgreentradegoods  = '{}' WHERE auctionhouse = '{}'", config->GetPercentages(AHB_GREEN_TG) , ahMapID);
        trans->Append("UPDATE mod_auctionhousebot SET percentbluetradegoods   = '{}' WHERE auctionhouse = '{}'", config->GetPercentages(AHB_BLUE_TG)  , ahMapID);
        trans->Append("UPDATE mod_auctionhousebot SET percentpurpletradegoods = '{}' WHERE auctionhouse = '{}'", config->GetPercentages(AHB_PURPLE_TG), ahMapID);
        trans->Append("UPDATE mod_auctionhousebot SET percentorangetradegoods = '{}' WHERE auctionhouse = '{}'", config->GetPercentages(AHB_ORANGE_TG), ahMapID);
        trans->Append("UPDATE mod_auctionhousebot SET percentyellowtradegoods = '{}' WHERE auctionhouse = '{}'", config->GetPercentages(AHB_YELLOW_TG), ahMapID);
        trans->Append("UPDATE mod_auctionhousebot SET percentgreyitems        = '{}' WHERE auctionhouse = '{}'", config->GetPercentages(AHB_GREY_I)   , ahMapID);
        trans->Append("UPDATE mod_auctionhousebot SET percentwhiteitems       = '{}' WHERE auctionhouse = '{}'", config->GetPercentages(AHB_WHITE_I)  , ahMapID);
        trans->Append("UPDATE mod_auctionhousebot SET percentgreenitems       = '{}' WHERE auctionhouse = '{}'", config->GetPercentages(AHB_GREEN_I)  , ahMapID);
        trans->Append("UPDATE mod_auctionhousebot SET percentblueitems        = '{}' WHERE auctionhouse = '{}'", config->GetPercentages(AHB_BLUE_I)   , ahMapID);
        trans->Append("UPDATE mod_auctionhousebot SET percentpurpleitems      = '{}' WHERE auctionhouse = '{}'", config->GetPercentages(AHB_PURPLE_I) , ahMapID);
        trans->Append("UPDATE mod_auctionhousebot SET percentorangeitems      = '{}' WHERE auctionhouse = '{}'", config->GetPercentages(AHB_ORANGE_I) , ahMapID);
        trans->Append("UPDATE mod_auctionhousebot SET percentyellowitems      = '{}' WHERE auctionhouse = '{}'", config->GetPercentages(AHB_YELLOW_I) , ahMapID);

        WorldDatabase.CommitTransaction(trans);

        break;
    }
    case AHBotCommand::minprice:
    {
        char * param1   = strtok(args, " ");
        uint32 minPrice = (uint32) strtoul(param1, NULL, 0);

        WorldDatabase.Execute("UPDATE mod_auctionhousebot SET minprice{} = '{}' WHERE auctionhouse = '{}'", color, minPrice, ahMapID);

        config->SetMinPrice(col, minPrice);

        break;
    }
    case AHBotCommand::maxprice:
    {
        char * param1   = strtok(args, " ");
        uint32 maxPrice = (uint32) strtoul(param1, NULL, 0);

        WorldDatabase.Execute("UPDATE mod_auctionhousebot SET maxprice{} = '{}' WHERE auctionhouse = '{}'", color, maxPrice, ahMapID);

        config->SetMaxPrice(col, maxPrice);

        break;
    }
    case AHBotCommand::minbidprice:
    {
        char * param1      = strtok(args, " ");
        uint32 minBidPrice = (uint32) strtoul(param1, NULL, 0);

        WorldDatabase.Execute("UPDATE mod_auctionhousebot SET minbidprice{} = '{}' WHERE auctionhouse = '{}'", color, minBidPrice, ahMapID);

        config->SetMinBidPrice(col, minBidPrice);

        break;
    }
    case AHBotCommand::maxbidprice:
    {
        char * param1      = strtok(args, " ");
        uint32 maxBidPrice = (uint32) strtoul(param1, NULL, 0);

        WorldDatabase.Execute("UPDATE mod_auctionhousebot SET maxbidprice{} = '{}' WHERE auctionhouse = '{}'", color, maxBidPrice, ahMapID);

        config->SetMaxBidPrice(col, maxBidPrice);

        break;
    }
    case AHBotCommand::maxstack:
    {
        char * param1   = strtok(args, " ");
        uint32 maxStack = (uint32) strtoul(param1, NULL, 0);

        WorldDatabase.Execute("UPDATE mod_auctionhousebot SET maxstack{} = '{}' WHERE auctionhouse = '{}'", color, maxStack, ahMapID);

        config->SetMaxStack(col, maxStack);

        break;
    }
    case AHBotCommand::buyerprice:
    {
        char * param1     = strtok(args, " ");
        uint32 buyerPrice = (uint32) strtoul(param1, NULL, 0);

        WorldDatabase.Execute("UPDATE mod_auctionhousebot SET buyerprice{} = '{}' WHERE auctionhouse = '{}'", color, buyerPrice, ahMapID);

        config->SetBuyerPrice(col, buyerPrice);

        break;
    }
    case AHBotCommand::bidinterval:
    {
        char * param1      = strtok(args, " ");
        uint32 bidInterval = (uint32) strtoul(param1, NULL, 0);

        WorldDatabase.Execute("UPDATE mod_auctionhousebot SET buyerbiddinginterval = '{}' WHERE auctionhouse = '{}'", bidInterval, ahMapID);

        config->SetBiddingInterval(bidInterval);

        break;
    }
    case AHBotCommand::bidsperinterval:
    {
        char * param1          = strtok(args, " ");
        uint32 bidsPerInterval = (uint32) strtoul(param1, NULL, 0);

        WorldDatabase.Execute("UPDATE mod_auctionhousebot SET buyerbidsperinterval = '{}' WHERE auctionhouse = '{}'", bidsPerInterval, ahMapID);

        config->SetBidsPerInterval(bidsPerInterval);

        break;
    }
    default:
        break;
    }
}

// =============================================================================
// Initialization of the bot
// =============================================================================

void AuctionHouseBot::Initialize(AHBConfig* allianceConfig, AHBConfig* hordeConfig, AHBConfig* neutralConfig)
{
    // 
    // Save the pointer for the configurations
    // 

    _allianceConfig = allianceConfig;
    _hordeConfig    = hordeConfig;
    _neutralConfig  = neutralConfig;

    //
    // Done
    //

    LOG_INFO("module", "AHBot [{}]: initialization complete", uint32(_id));
}
