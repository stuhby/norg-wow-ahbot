--
-- Norg fork: weighted stocking for the auction house bot.
--
-- WHY THIS EXISTS
-- Upstream picks each listing with urand(0, bin.size() - 1) over a std::set of
-- item ids, i.e. every distinct item type is equally likely. On a real server
-- that is badly wrong: there are ~7,500 distinct green gear types (the Monkey /
-- Eagle / Bear suffix variants) but only ~450 white trade goods, so a uniform
-- draw fills the house with random greens and almost never stocks the staples
-- players actually buy. Measured on Norg before this change: 1,782 listings
-- contained 26 cloth and ZERO Linen / Wool / Silk / Mageweave.
--
-- HOW IT WORKS
-- Every eligible item is matched against the rules below. The highest-priority
-- matching rule wins; its weight becomes the number of times that item id is
-- pushed into the selection vector. A uniform index into that vector is
-- therefore a weighted pick. Weight 0 is NOT allowed to mean "never" -- use the
-- existing mod_auctionhousebot_disabled_items table for exclusions, so that the
-- two mechanisms stay separate and a weight change can never silently remove an
-- item from the game's economy entirely.
--
-- TUNING
-- These are data, not code: edit and restart worldserver, no rebuild. Weight is
-- relative, not absolute -- only ratios matter. Rough intent:
--     100  staple crafting mats (cloth, ore, herb, leather) -- always stocked
--      60  other trade goods and common consumables
--      25  recipes, white gear
--       8  green gear  (huge pool, so this still yields ~0.3 listings each)
--       3  blue gear
--       1  epic / legendary -- present but rare
--
SET @PATCH := 'mod_ahbot_weights_2026_08_13';

DROP TABLE IF EXISTS `mod_auctionhousebot_weights`;

CREATE TABLE `mod_auctionhousebot_weights` (
  `rule_id`      INT UNSIGNED NOT NULL AUTO_INCREMENT,
  `priority`     INT UNSIGNED NOT NULL DEFAULT 0
                 COMMENT 'highest matching priority wins; ties resolved by lowest rule_id',
  `item_entry`   INT UNSIGNED NOT NULL DEFAULT 0
                 COMMENT 'exact item override; 0 = match by the class/quality fields below',
  `item_class`   INT NOT NULL DEFAULT -1 COMMENT '-1 = any. 0 consumable 2 weapon 4 armor 7 tradegoods 9 recipe',
  `item_subclass` INT NOT NULL DEFAULT -1 COMMENT '-1 = any. For class 7: 5 cloth 6 leather 7 metal 9 herb',
  `quality_min`  TINYINT UNSIGNED NOT NULL DEFAULT 0,
  `quality_max`  TINYINT UNSIGNED NOT NULL DEFAULT 7,
  `ilvl_min`     INT UNSIGNED NOT NULL DEFAULT 0,
  `ilvl_max`     INT UNSIGNED NOT NULL DEFAULT 100000,
  `stackable_min` INT NOT NULL DEFAULT -1
                 COMMENT '-1 = any; >1 matches only commodities that stack (a good proxy for "mat")',
  `weight`       INT UNSIGNED NOT NULL DEFAULT 10
                 COMMENT 'relative stocking frequency; clamped to 1..1000 in code',
  `comment`      VARCHAR(255) NOT NULL DEFAULT '',
  PRIMARY KEY (`rule_id`),
  KEY `idx_priority` (`priority`),
  KEY `idx_entry` (`item_entry`)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4
  COMMENT='Norg fork: relative stocking weights for AHBot item selection';

--
-- Priority 0: the catch-all. Anything not matched by a more specific rule below
-- still gets stocked, just rarely. This is what guarantees "any real item can
-- appear" -- there is no silent exclusion.
--
INSERT INTO `mod_auctionhousebot_weights`
  (`priority`,`item_class`,`quality_min`,`quality_max`,`weight`,`comment`) VALUES
  (0, -1, 0, 7, 5, 'catch-all: everything is possible, nothing is common');

--
-- Priority 10: broad shape by quality. Rarity falls off steeply, which is what
-- keeps epics scarce without ever making them impossible.
--
INSERT INTO `mod_auctionhousebot_weights`
  (`priority`,`item_class`,`quality_min`,`quality_max`,`weight`,`comment`) VALUES
  (10, -1, 1, 1, 25, 'white: common'),
  (10, -1, 2, 2,  8, 'green: large pool, keep per-item count low'),
  (10, -1, 3, 3,  3, 'blue: uncommon on the shelf'),
  (10, -1, 4, 4,  1, 'epic: rare'),
  (10, -1, 5, 7,  1, 'legendary/artifact: rare');

--
-- Priority 20: gear is deliberately damped. The green gear pool alone is ~7,500
-- distinct types; without this the house fills with suffix variants nobody is
-- shopping for. Endgame gear is damped hardest so the AH never substitutes for
-- actually raiding.
--
INSERT INTO `mod_auctionhousebot_weights`
  (`priority`,`item_class`,`quality_min`,`quality_max`,`ilvl_min`,`ilvl_max`,`weight`,`comment`) VALUES
  (20, 2, 2, 2, 0, 100000, 8, 'weapons green'),
  (20, 4, 2, 2, 0, 100000, 8, 'armor green'),
  (20, 2, 3, 3, 0, 100000, 3, 'weapons blue'),
  (20, 4, 3, 3, 0, 100000, 3, 'armor blue'),
  (20, 2, 4, 7, 0, 100000, 1, 'weapons epic+'),
  (20, 4, 4, 7, 0, 100000, 1, 'armor epic+');

INSERT INTO `mod_auctionhousebot_weights`
  (`priority`,`item_class`,`quality_min`,`quality_max`,`ilvl_min`,`weight`,`comment`) VALUES
  (25, 2, 3, 7, 187, 1, 'weapons: endgame ilvl damped hardest'),
  (25, 4, 3, 7, 187, 1, 'armor: endgame ilvl damped hardest');

--
-- Priority 30: trade goods are the backbone of a real auction house. These are
-- what players actually shop for, so they are stocked heavily and reliably.
--
INSERT INTO `mod_auctionhousebot_weights`
  (`priority`,`item_class`,`quality_min`,`quality_max`,`weight`,`comment`) VALUES
  (30, 7, 0, 1, 60, 'trade goods white'),
  (30, 7, 2, 2, 30, 'trade goods green'),
  (30, 7, 3, 7, 10, 'trade goods blue+');

--
-- Priority 40: the staples. Cloth / leather / metal+stone / herb are the mats
-- behind First Aid, Tailoring, Blacksmithing, Alchemy and the rest. These carry
-- the highest weight in the whole table -- a player must always be able to buy
-- Wool Cloth, which was the concrete failure that motivated this fork.
--
INSERT INTO `mod_auctionhousebot_weights`
  (`priority`,`item_class`,`item_subclass`,`quality_min`,`quality_max`,`weight`,`comment`) VALUES
  (40, 7,  5, 0, 2, 100, 'cloth'),
  (40, 7,  6, 0, 2, 100, 'leather'),
  (40, 7,  7, 0, 2, 100, 'metal and stone'),
  (40, 7,  9, 0, 2, 100, 'herbs'),
  (40, 7,  4, 0, 2,  70, 'jewelcrafting stock'),
  (40, 7, 12, 0, 2,  70, 'enchanting materials'),
  (40, 7,  8, 0, 2,  50, 'meat / cooking');

--
-- Priority 45: consumables. Potions, food and drink move constantly on a real
-- server, especially at the levels people are actually playing.
--
INSERT INTO `mod_auctionhousebot_weights`
  (`priority`,`item_class`,`quality_min`,`quality_max`,`weight`,`comment`) VALUES
  (45, 0, 0, 1, 60, 'consumables common'),
  (45, 0, 2, 7, 20, 'consumables uncommon+');

--
-- Priority 50: recipes. Present in reasonable numbers -- a real AH always has a
-- recipe page -- but they are a long tail, so they do not crowd out the mats.
--
INSERT INTO `mod_auctionhousebot_weights`
  (`priority`,`item_class`,`quality_min`,`quality_max`,`weight`,`comment`) VALUES
  (50, 9, 0, 1, 25, 'recipes white'),
  (50, 9, 2, 2, 12, 'recipes green'),
  (50, 9, 3, 7,  4, 'recipes blue+');
