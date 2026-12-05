// Spell.dbc description substitution, checked against text the native 2.4.3
// client printed on pair 2 (GameTooltip lines recorded by the TooltipDump
// addon: _experiments/20261117T181655.755643Z.talent_tooltip_pair2/r5_native.lua).
// Records hold the TBC Spell.dbc values of the spells named.

#include "tbc_data_test_util.hpp"
#include <catch2/catch_amalgamated.hpp>

#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include "game/spell_description_format.hpp"

using namespace wowee::game;

namespace {

struct Fixture {
    std::map<uint32_t, SpellDescriptionRecord> spells;
    std::map<std::string, double> player;
    std::vector<std::string> unresolved;
    SpellDescriptionEnvironment env;

    Fixture() {
        env.spell = [this](uint32_t id) -> const SpellDescriptionRecord* {
            const auto it = spells.find(id);
            return it == spells.end() ? nullptr : &it->second;
        };
        env.player = [this](const std::string& name, double& out) {
            const auto it = player.find(name);
            if (it == player.end()) return false;
            out = it->second;
            return true;
        };
        env.unresolved = [this](const std::string& token) { unresolved.push_back(token); };
        env.casterLevel = 40;
    }
};

SpellDescriptionRecord effect(int32_t base, int32_t die = 1, int32_t dice = 1) {
    SpellDescriptionRecord r;
    r.basePoints[0] = base;
    r.dieSides[0] = die;
    r.baseDice[0] = dice;
    return r;
}

}  // namespace

TEST_CASE("Improved Gouge divides its effect by 1000", "[spell-description]") {
    Fixture f;
    f.spells[13741] = effect(499);
    CHECK(formatSpellDescriptionText(13741,
        "Increases the effect duration of your Gouge ability by $/1000;S1 sec.", f.env) ==
        "Increases the effect duration of your Gouge ability by 0.5 sec.");
    f.spells[13742] = effect(-45001);
    CHECK(formatSpellDescriptionText(13742, "abilities by $/1000;s1 sec.", f.env) ==
          "abilities by 45 sec.");
}

TEST_CASE("Proc chance, charges, duration and cross-spell durations", "[spell-description]") {
    Fixture f;
    SpellDescriptionRecord kick = effect(0);
    kick.procChance = 50;
    f.spells[13754] = kick;
    SpellDescriptionRecord silence;
    silence.durationMs = 2000;
    f.spells[18425] = silence;
    CHECK(formatSpellDescriptionText(13754,
        "Gives your Kick ability a $h% chance to silence the target for $18425d.", f.env) ==
        "Gives your Kick ability a 50% chance to silence the target for 2 sec.");

    SpellDescriptionRecord hemo;
    hemo.basePoints[1] = 109; hemo.dieSides[1] = 1; hemo.baseDice[1] = 1;
    hemo.basePoints[2] = 12; hemo.dieSides[2] = 1; hemo.baseDice[2] = 1;
    hemo.procCharges = 10;
    hemo.durationMs = 15000;
    f.spells[16511] = hemo;
    CHECK(formatSpellDescriptionText(16511,
        "deals $s2% weapon damage ... by up to $s3.  Lasts $n charges or $d.", f.env) ==
        "deals 110% weapon damage ... by up to 13.  Lasts 10 charges or 15 sec.");
}

TEST_CASE("Level scaling truncates like the server", "[spell-description]") {
    Fixture f;
    // Serrated Blades rank 1, effect 2: -1 base, -2.67 per level, level 40.
    SpellDescriptionRecord r;
    r.basePoints[1] = -1; r.dieSides[1] = 1; r.baseDice[1] = 1;
    r.realPointsPerLevel[1] = -2.67f;
    f.spells[14171] = r;
    CHECK(formatSpellDescriptionText(14171, "ignore $s2 of your target's Armor", f.env) ==
          "ignore 106 of your target's Armor");
}

TEST_CASE("Expressions with combo points and attack power", "[spell-description]") {
    Fixture f;
    // Eviscerate rank 10: 59 base, 121 die, 185 per combo point; AP 200.
    SpellDescriptionRecord r = effect(59, 121, 1);
    r.pointsPerComboPoint[0] = 185.0f;
    f.spells[26865] = r;
    f.player["AP"] = 200.0;
    CHECK(formatSpellDescriptionText(26865,
        "   1 point  : ${$m1+($b1*1)+$AP*0.03}-${$M1+($b1*1)+$AP*0.03} damage", f.env) ==
        "   1 point  : 251-371 damage");
}

TEST_CASE("Plural follows the number before it, whitespace is kept", "[spell-description]") {
    Fixture f;
    SpellDescriptionRecord r = effect(0);
    r.basePoints[1] = 0; r.dieSides[1] = 1; r.baseDice[1] = 1;
    f.spells[1776] = r;
    CHECK(formatSpellDescriptionText(1776, "Any damage.  Awards $s2 combo $lpoint:points;.", f.env) ==
          "Any damage.  Awards 1 combo point.");
    f.spells[14183] = effect(1);
    CHECK(formatSpellDescriptionText(14183, "adds $s1 combo $lpoint:points;", f.env) ==
          "adds 2 combo points");
}

TEST_CASE("Regeneration totals are not whole ticks", "[spell-description]") {
    Fixture f;
    // Food 433 (Darnassian Bleu): 17 per 5 sec, aura 84, 18 sec.
    SpellDescriptionRecord r = effect(16);
    r.auraType[0] = 84;
    r.durationMs = 18000;
    f.spells[433] = r;
    CHECK(formatSpellDescriptionText(433, "Restores $o1 health over $d.", f.env) ==
          "Restores 61 health over 18 sec.");
}

TEST_CASE("Unknown tokens stay visible and are reported", "[spell-description]") {
    Fixture f;
    f.spells[1] = effect(0);
    CHECK(formatSpellDescriptionText(1, "Deals ${$MW*2} damage", f.env) == "Deals ${$MW*2} damage");
    REQUIRE(f.unresolved.size() == 1);
    CHECK(f.unresolved[0] == "${$MW*2}");
}

TEST_CASE("Durations use the largest whole unit", "[spell-description]") {
    CHECK(formatSpellDescriptionDuration(6000) == "6 sec");
    CHECK(formatSpellDescriptionDuration(1800000) == "30 min");
    CHECK(formatSpellDescriptionDuration(7200000) == "2 hrs");
    CHECK(formatSpellDescriptionDuration(3600000) == "1 hour");
    CHECK(formatSpellDescriptionDuration(1500) == "1.5 sec");
}

TEST_CASE("An aura tooltip states its stacked amount", "[spell-description]") {
    // Native pair 8: Sunder Armor 25225 ($s1 = 520) at three stacks reads
    // "Armor decreased by 1560." (_experiments/20261118T0807.aura_tooltip_dispel).
    Fixture f;
    f.spells[25225] = effect(-521);
    CHECK(formatSpellDescriptionText(25225, "Armor decreased by $s1.", f.env) ==
          "Armor decreased by 520.");
    f.env.auraStacks = 3;
    CHECK(formatSpellDescriptionText(25225, "Armor decreased by $s1.", f.env) ==
          "Armor decreased by 1560.");
}

TEST_CASE("Damage modifiers change direct damage effects only", "[spell-description]") {
    Fixture f;
    // Native 2.4.3, Improved Eviscerate rank 1 (+5%): "254-380" at AP 200.
    SpellDescriptionRecord evisc = effect(59, 121, 1);
    evisc.pointsPerComboPoint[0] = 185.0f;
    evisc.effectType[0] = 2;
    f.spells[26865] = evisc;
    f.player["AP"] = 200.0;
    // Ambush rank 7: weapon percent damage 275 in effect 2, combo point in 3;
    // the server's +15% reads "316 to 317%" and still "1 combo point".
    SpellDescriptionRecord ambush;
    ambush.basePoints[1] = 274; ambush.dieSides[1] = 1; ambush.baseDice[1] = 1; ambush.effectType[1] = 31;
    ambush.basePoints[2] = 0; ambush.dieSides[2] = 1; ambush.baseDice[2] = 1; ambush.effectType[2] = 80;
    f.spells[27441] = ambush;
    f.env.damageModifiers = [](uint32_t id) {
        return id == 26865 ? std::pair<int32_t, int32_t>{0, 5} : std::pair<int32_t, int32_t>{0, 15};
    };
    CHECK(formatSpellDescriptionText(26865,
        "${$m1+($b1*1)+$AP*0.03}-${$M1+($b1*1)+$AP*0.03}", f.env) == "254-380");
    CHECK(formatSpellDescriptionText(27441, "causing $s2% weapon damage. Awards $s3 combo", f.env) ==
          "causing 316 to 317% weapon damage. Awards 1 combo");
}

TEST_CASE("Seal of Righteousness and Maim evaluate $HND, $mw, and $MW", "[spell-description]") {
    Fixture f;
    f.spells[20154] = effect(1999);  // $m1 = 2000
    f.spells[20154].durationMs = 30000;
    f.player["HND"] = 1.0;
    f.player["MWS"] = 2.0;
    f.player["mw"] = 100.0;
    f.player["MW"] = 200.0;
    const std::string sorExpr =
        "granting each melee attack an additional "
        "${$cond($eq($HND,1),0.85*($m1*1.2*1.03*$MWS/100)+0.03*($MW+$mw)/2-1,"
        "1.2*($m1*1.2*1.03*$MWS/100)+0.03*($MW+$mw)/2+1)} Holy damage";
    // 1H: 0.85 * (2000*1.2*1.03*2/100) + 0.03*150 - 1 = 42.024 + 4.5 - 1 = 45.524 -> 46
    CHECK(formatSpellDescriptionText(20154, sorExpr, f.env) ==
          "granting each melee attack an additional 46 Holy damage");
    // 2H: 1.2 * 49.44 + 4.5 + 1 = 64.828 -> 65
    f.player["HND"] = 2.0;
    CHECK(formatSpellDescriptionText(20154, sorExpr, f.env) ==
          "granting each melee attack an additional 65 Holy damage");
    CHECK(f.unresolved.empty());

    SpellDescriptionRecord maim = effect(128, 1, 1);  // $m1=$M1=129
    maim.pointsPerComboPoint[0] = 84.0f;
    f.spells[22570] = maim;
    CHECK(formatSpellDescriptionText(22570,
        "1 point : ${$b1*1+$m1+$mw}-${$b1*1+$M1+$MW} damage", f.env) ==
        "1 point : 313-413 damage");
    CHECK(f.unresolved.empty());
}

TEST_CASE("Cross-spell divided tokens ($<id>/N;s1) resolve for Refreshment and rations", "[spell-description]") {
    Fixture f;
    f.spells[33725] = effect(1199);  // $s1 = 1200 -> /5 = 240
    f.spells[44166] = effect(0);
    CHECK(formatSpellDescriptionText(44166,
        "Restores $33725/5;s1 health and 240 mana per second.", f.env) ==
        "Restores 240 health and 240 mana per second.");
    f.spells[25695] = effect(749);   // 750 / 5 = 150
    f.spells[25696] = effect(0);
    f.spells[25696].basePoints[1] = 499;
    f.spells[25696].dieSides[1] = 1;
    f.spells[25696].baseDice[1] = 1;
    f.spells[24411] = effect(0);
    CHECK(formatSpellDescriptionText(24411,
        "Restores $25695/5;s1 health and $25696/5;s2 mana per second.", f.env) ==
        "Restores 150 health and 100 mana per second.");
    CHECK(f.unresolved.empty());
}

TEST_CASE("Unlimited duration formats as until cancelled and zero duration/period format as 0", "[spell-description]") {
    CHECK(formatSpellDescriptionDuration(-1) == "until cancelled");
    CHECK(formatSpellDescriptionDuration(0) == "0 sec");

    Fixture f;
    f.spells[2481] = effect(0);
    f.spells[2481].durationMs = -1;
    CHECK(formatSpellDescriptionText(2481, "Lasts $d.", f.env) == "Lasts until cancelled.");

    f.spells[42208] = effect(149);  // Blizzard triggered damage: amplitudeMs = 0
    f.spells[10] = effect(0);
    CHECK(formatSpellDescriptionText(10,
        "$42208s1 Frost damage every $42208t1 $lsecond:seconds;.", f.env) ==
        "150 Frost damage every 0 seconds.");

    f.spells[30004] = effect(0);  // durationMs = 0
    CHECK(formatSpellDescriptionText(30004, "within $d1 seconds.", f.env) ==
          "within 0 sec seconds.");
    CHECK(f.unresolved.empty());
}

TEST_CASE("Full TBC Spell.dbc corpus has zero unexpected unresolved tokens", "[spell-description][corpus]") {
    namespace fs = std::filesystem;
    const fs::path base = wowee::test::tbcAssetPath("dbfilesclient");
    if (!fs::exists(base / "spell.dbc")) {
        SUCCEED("TBC DBCs not present in this environment; skipping corpus sweep");
        return;
    }

    struct RawDbc {
        uint32_t records = 0, recSize = 0;
        size_t strBase = 0;
        std::vector<uint8_t> raw;
        std::unordered_map<uint32_t, uint32_t> idToRow;
        bool load(const fs::path& p) {
            std::ifstream in(p, std::ios::binary);
            if (!in) return false;
            raw.assign(std::istreambuf_iterator<char>(in), {});
            if (raw.size() < 20 || std::memcmp(raw.data(), "WDBC", 4) != 0) return false;
            std::memcpy(&records, raw.data() + 4, 4);
            std::memcpy(&recSize, raw.data() + 12, 4);
            strBase = 20u + static_cast<size_t>(records) * recSize;
            idToRow.reserve(records);
            for (uint32_t r = 0; r < records; ++r) idToRow[u32(r, 0)] = r;
            return strBase <= raw.size();
        }
        uint32_t u32(uint32_t r, uint32_t c) const {
            uint32_t v = 0;
            std::memcpy(&v, raw.data() + 20u + static_cast<size_t>(r) * recSize + c * 4u, 4);
            return v;
        }
        int32_t i32(uint32_t r, uint32_t c) const {
            int32_t v = 0;
            std::memcpy(&v, raw.data() + 20u + static_cast<size_t>(r) * recSize + c * 4u, 4);
            return v;
        }
        float f32(uint32_t r, uint32_t c) const {
            float v = 0.0f;
            std::memcpy(&v, raw.data() + 20u + static_cast<size_t>(r) * recSize + c * 4u, 4);
            return v;
        }
        std::string str(uint32_t r, uint32_t c) const {
            const uint32_t off = u32(r, c);
            if (off == 0 || strBase + off >= raw.size()) return {};
            return std::string(reinterpret_cast<const char*>(raw.data() + strBase + off));
        }
    };

    RawDbc spellDbc, durDbc, radDbc, rngDbc;
    REQUIRE(spellDbc.load(base / "spell.dbc"));
    REQUIRE(durDbc.load(base / "spellduration.dbc"));
    REQUIRE(radDbc.load(base / "spellradius.dbc"));
    REQUIRE(rngDbc.load(base / "spellrange.dbc"));

    std::unordered_map<uint32_t, SpellDescriptionRecord> recs;
    recs.reserve(spellDbc.records);
    for (uint32_t row = 0; row < spellDbc.records; ++row) {
        SpellDescriptionRecord r;
        for (int e = 0; e < 3; ++e) {
            r.effectType[e] = spellDbc.u32(row, 65 + e);
            r.dieSides[e] = spellDbc.i32(row, 68 + e);
            r.baseDice[e] = spellDbc.i32(row, 71 + e);
            r.dicePerLevel[e] = spellDbc.f32(row, 74 + e);
            r.realPointsPerLevel[e] = spellDbc.f32(row, 77 + e);
            r.basePoints[e] = spellDbc.i32(row, 80 + e);
            if (const uint32_t radId = spellDbc.u32(row, 92 + e); radId != 0) {
                if (auto it = radDbc.idToRow.find(radId); it != radDbc.idToRow.end())
                    r.radius[e] = radDbc.f32(it->second, 1);
            }
            r.auraType[e] = spellDbc.u32(row, 95 + e);
            r.amplitudeMs[e] = spellDbc.u32(row, 98 + e);
            r.multipleValue[e] = spellDbc.f32(row, 101 + e);
            r.chainTargets[e] = spellDbc.u32(row, 104 + e);
            r.miscValue[e] = spellDbc.i32(row, 110 + e);
            r.pointsPerComboPoint[e] = spellDbc.f32(row, 119 + e);
            r.damageMultiplier[e] = spellDbc.f32(row, 206 + e);
        }
        if (const uint32_t durId = spellDbc.u32(row, 34); durId != 0) {
            if (auto it = durDbc.idToRow.find(durId); it != durDbc.idToRow.end())
                r.durationMs = durDbc.i32(it->second, 1);
        }
        if (const uint32_t rngId = spellDbc.u32(row, 40); rngId != 0) {
            if (auto it = rngDbc.idToRow.find(rngId); it != rngDbc.idToRow.end())
                r.rangeMax = rngDbc.f32(it->second, 2);
        }
        r.procChance = spellDbc.u32(row, 29);
        r.procCharges = spellDbc.u32(row, 30);
        r.maxLevel = spellDbc.u32(row, 31);
        r.baseLevel = spellDbc.u32(row, 32);
        r.spellLevel = spellDbc.u32(row, 33);
        r.stackAmount = spellDbc.u32(row, 43);
        r.maxTargetLevel = spellDbc.u32(row, 198);
        r.maxTargets = spellDbc.u32(row, 202);
        recs.emplace(spellDbc.u32(row, 0), r);
    }

    SpellDescriptionEnvironment env;
    env.casterLevel = 70;
    env.homeName = "Shattrath City";
    env.spell = [&](uint32_t id) -> const SpellDescriptionRecord* {
        auto it = recs.find(id);
        return it == recs.end() ? nullptr : &it->second;
    };
    env.knowsSpell = [](uint32_t) { return false; };
    env.player = [](const std::string& name, double& out) -> bool {
        if (name == "AP")  { out = 1200.0; return true; }
        if (name == "RAP") { out = 1100.0; return true; }
        if (name == "PL")  { out = 70.0; return true; }
        if (name == "HND") { out = 1.0; return true; }
        if (name == "mwb" || name == "mw") { out = 150.0; return true; }
        if (name == "MWB" || name == "MW") { out = 250.0; return true; }
        if (name == "MWS") { out = 2.6; return true; }
        if (name == "rwb") { out = 120.0; return true; }
        if (name == "RWB") { out = 210.0; return true; }
        return false;
    };

    // Known Blizzard TBC 2.4.3 Spell.dbc authoring bugs: references to deleted
    // spell IDs or missing-$ typos in Blizzard's own strings.
    const std::set<std::string> knownBlizzardBroken = {
        "$33280a1", "$8320s1", "$8320s2", "$8320d", "$14207s1", "$14207d",
        "$19718d", "$20734s1", "$30730s1", "$30730d", "$34647d",
        "$38514s1", "$38514s2", "${r1/10}"
    };

    const auto hasStandaloneNan = [](const std::string& s) {
        for (size_t pos = 0; (pos = s.find("nan", pos)) != std::string::npos; pos += 3) {
            const bool leftAlpha = pos > 0 && std::isalpha(static_cast<unsigned char>(s[pos - 1]));
            const bool rightAlpha = pos + 3 < s.size() && std::isalpha(static_cast<unsigned char>(s[pos + 3]));
            if (!leftAlpha && !rightAlpha) return true;
        }
        return false;
    };

    std::vector<std::string> unexpected;
    for (uint32_t row = 0; row < spellDbc.records; ++row) {
        const uint32_t id = spellDbc.u32(row, 0);
        for (uint32_t col : {161u, 178u}) {
            const std::string raw = spellDbc.str(row, col);
            if (raw.empty()) continue;
            env.unresolved = [&](const std::string& tok) {
                if (knownBlizzardBroken.count(tok) == 0) {
                    unexpected.push_back(std::to_string(id) + ": " + tok);
                }
            };
            const std::string out = formatSpellDescriptionText(id, raw, env);
            CHECK_FALSE(hasStandaloneNan(out));
            CHECK(out.find("NaN") == std::string::npos);
        }
    }
    INFO("Unexpected unresolved tokens (" << unexpected.size() << "): "
         << (unexpected.empty() ? "none" : unexpected.front()));
    CHECK(unexpected.empty());
}
