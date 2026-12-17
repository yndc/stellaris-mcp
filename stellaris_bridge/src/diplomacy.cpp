#include "alert_manager.hpp"
#include "command_builder.hpp"
#include "contacts_manager.hpp"
#include "fleet_access.hpp"
#include "game_state.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <map>
#include <stdexcept>

namespace bridge {
namespace {
using json = nlohmann::json;
using Address = uintptr_t;
namespace ent = sdk::ent;
namespace action = ent::CDiplomaticAction;
constexpr uint32_t invalid = UINT32_MAX;
constexpr int64_t scale = 100000;

// These flags were checked against every definition in the 4.6.2 script databases.
namespace build462 {
constexpr uint32_t timestamp = 0x6B12A621;
constexpr auto tradable = 0x280;
constexpr auto hiddenTerm = 0x160;
constexpr auto hiddenPreset = 0x231;
} // namespace build462

// 4.6.2. The serialized "type" at +0x28 is the action state.
// The script definition consulted by the game lives after the timeout.
constexpr auto actionDefinition = action::timeout + 8;
constexpr auto actionPayload = 0x20; // CDiploActionProposeCommand owns this action
constexpr auto actionRecord = 0x10;
constexpr auto proposalRecord = 0x30;

bool copyBytes(void* out, Address address, size_t size) {
    __try {
        std::memcpy(out, reinterpret_cast<const void*>(address), size);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

template <class T> T read(Address address) {
    T result{};
    if (!address || !copyBytes(&result, address, sizeof result))
        throw std::runtime_error("Could not read diplomacy state");
    return result;
}

std::string keyOf(Address definition) {
    if (!definition) return {};
    Address text = definition + 0x20;
    size_t len = read<size_t>(text + 16);
    if (len == 0 || len > 256) return {};
    std::string result(len, '\0');
    if (!copyBytes(result.data(), len < 16 ? text : read<Address>(text), len))
        throw std::runtime_error("Unreadable script key");
    return result;
}

using Catalog = std::map<std::string, Address>;
Catalog catalog(Address global) {
    Catalog result;
    auto db = read<Address>(CommandBuilder::Get().Base() + global);
    auto n = read<uint32_t>(db + sdk::rt::TGameDatabase_count);
    auto items = read<Address>(db + sdk::rt::TGameDatabase_items);
    if (n > 8192 || (n && !items)) throw std::runtime_error("Invalid diplomacy database");
    for (uint32_t i = 0; i < n; ++i) {
        auto ptr = read<Address>(items + sizeof(Address) * i);
        auto key = keyOf(ptr);
        if (!key.empty()) result.emplace(key, ptr);
    }
    return result;
}

Address lookup(const Catalog& types, const std::string& key) {
    auto it = types.find(key);
    if (it == types.end()) throw std::runtime_error("Unknown script key: " + key);
    return it->second;
}

// Only write into a new, as yet unposted action, never a country or a live agreement.
template <class T> void set(Address address, T value) {
    std::memcpy(reinterpret_cast<void*>(address), &value, sizeof value);
}

uint32_t id(const json& p, const char* field) {
    if (!p.contains(field) || !p[field].is_number_integer() || p[field].get<uint64_t>() >= invalid)
        throw std::runtime_error(std::string("Missing or invalid ") + field);
    return p[field].get<uint32_t>();
}

json finish(NativeCommand& cmd, const json& p, json result) {
    const bool preview = p.value("preview", true);
    std::string reason;
    if (preview ? !cmd.IsValid(&reason) : !cmd.Post()) {
        if (!preview) reason = cmd.error();
        result["reason"] = AlertManager::Get().CleanPdxString(reason);
        if (result["reason"] == "") result["reason"] = "Unavailable under current game rules";
        result["valid"] = false;
        if (!preview) result["error"] = result["reason"];
    } else {
        result["valid"] = true;
    }
    result["posted"] = !preview && result["valid"].get<bool>();
    return result;
}

template <class Visit> void objects(Address global, ptrdiff_t field, Visit visit) {
    auto db = read<Address>(CommandBuilder::Get().Base() + global);
    if (!db) return;
    auto slots = read<Address>(db + 0x18);
    auto cap = read<uint32_t>(db + 0x20);
    if (cap > 65536) throw std::runtime_error("Invalid game database capacity");
    for (uint32_t i = 0; i < cap && slots; ++i) {
        auto obj = read<Address>(slots + i * 16 + 8);
        if (!obj) continue;
        auto ref = read<uint32_t>(obj + field);
        if (ref != invalid && (ref & 0xFFFFFF) == i) visit(obj, ref);
    }
}

// CCountry's serialized arrays are marked at their data pointer. Embedded CPdxArray
// objects start eight bytes earlier.
template <class Visit> void each(Address dataField, size_t stride, Visit visit) {
    auto n = read<uint32_t>(dataField + 12);
    auto ptr = read<Address>(dataField);
    if (n > 8192 || (n && !ptr)) throw std::runtime_error("Invalid diplomacy list");
    for (uint32_t i = 0; i < n; ++i) visit(ptr + i * stride);
}

namespace war = ent::CWar;
namespace goal = ent::CWarGoal;
using Participants = std::vector<uint32_t>;
Participants side(Address address) {
    Participants ids;
    each(address + sdk::rt::CPdxArray_data, 0x18,
         [&](Address participant) { ids.push_back(read<uint32_t>(participant + ent::SWarParticipant::country)); });
    return ids;
}

struct War {
    Address object;
    uint32_t ref;
    bool attacking;
    Participants attackers, defenders;
    uint32_t opponent() const { return (attacking ? defenders : attackers).front(); }
    bool leader(uint32_t player) const { return (attacking ? attackers : defenders).front() == player; }
};

std::vector<War> wars(uint32_t player) {
    std::vector<War> result;
    objects(sdk::db::CWar, sdk::rt::CWar_id, [&](Address obj, uint32_t ref) {
        if (read<uint8_t>(obj + war::end)) return;
        auto a = side(obj + war::attackers);
        auto d = side(obj + war::defenders);
        if (a.empty() || d.empty()) return;
        bool attacking = std::find(a.begin(), a.end(), player) != a.end();
        if (!attacking && std::find(d.begin(), d.end(), player) == d.end()) return;
        result.push_back({obj, ref, attacking, std::move(a), std::move(d)});
    });
    return result;
}

json warInfo(const War& w, uint32_t player) {
    auto o = w.object;
    bool chosen = read<uint8_t>(o + war::have_defender_war_goal);
    return {{"war_id", w.ref},
            {"name", PersistentNameText((void*)(o + war::name))},
            {"side", w.attacking ? "attacker" : "defender"},
            {"war_leader", w.leader(player)},
            {"attackers", w.attackers},
            {"defenders", w.defenders},
            {"opponent_leader_id", w.opponent()},
            {"attacker_goal", keyOf(read<Address>(o + war::attacker_war_goal + goal::type))},
            {"defender_goal",
             chosen ? json(keyOf(read<Address>(o + war::defender_war_goal + goal::type))) : json(nullptr)},
            {"attacker_exhaustion", read<int64_t>(o + war::attacker_war_exhaustion) / double(scale)},
            {"defender_exhaustion", read<int64_t>(o + war::defender_war_exhaustion) / double(scale)}};
}

void fillGoal(Address g, Address type, uint32_t player, uint32_t target, uint32_t warId) {
    set(g + goal::type, type);
    set(g + goal::actor, player);
    set(g + goal::target, target);
    set(g + goal::war, warId);
}

constexpr std::array<const char*, 3> peaceTerms{"status_quo", "surrender", "enforce_demands"};

std::string actionKey(Address obj) { return keyOf(read<Address>(obj + actionDefinition)); }

struct Offer {
    Address object;
    uint64_t token;
    uint32_t sender;
    bool vote;
};

std::vector<Offer> inbox(Address country, uint32_t player) {
    std::vector<Offer> result;
    each(country + ent::CCountry::incoming_actions, actionRecord, [&](Address entry) {
        auto obj = read<Address>(entry + 8);
        if (!obj || read<uint32_t>(obj + action::recipient) != player) return;
        auto token = read<uint64_t>(obj + action::id);
        if (token && uint32_t(token) == player)
            result.push_back({obj, token, read<uint32_t>(obj + action::actor), false});
    });
    // Votes are held by the proposing country. Only surface ballots on which
    // the local player is listed as a pending voter. The vote command's own
    // validation only checks that the ID is nonzero.
    objects(sdk::db::CCountry, sdk::rt::CCountry_id, [&](Address owner, uint32_t sender) {
        each(owner + ent::CCountry::proposed_actions, proposalRecord, [&](Address proposal) {
            auto obj = read<Address>(proposal + 8);
            if (!obj || read<uint32_t>(obj + action::actor) != sender) return;
            auto token = read<uint64_t>(obj + action::id);
            if (!token || uint32_t(token) != sender) return;
            each(proposal + ent::CProposedAction::vote - 12, 16, [&](Address vote) {
                if (read<uint32_t>(vote + 8) == player && read<uint32_t>(vote + 12) == 2)
                    result.push_back({obj, token, sender, true});
            });
        });
    });
    return result;
}

json offerInfo(const Offer& offer) {
    return {{"offer_id", std::to_string(offer.token)},
            {"kind", offer.vote ? "vote" : "proposal"},
            {"sender_id", offer.sender},
            {"recipient_id", read<uint32_t>(offer.object + action::recipient)},
            {"action", actionKey(offer.object)}};
}

NativeCommand response(const Offer& offer, uint32_t player, bool accept) {
    auto& builder = CommandBuilder::Get();
    if (offer.vote) {
        namespace vote = sdk::cmd::diplo_action_vote_command;
        auto cmd = builder.Create(vote::kSpec);
        cmd.Set<uint64_t>(vote::id, offer.token)
            .Set<uint32_t>(vote::voter, player)
            .Set<uint8_t>(vote::vote, accept);
        return cmd;
    }
    namespace reply = sdk::cmd::diplo_action_respond_command;
    auto cmd = builder.Create(reply::kSpec);
    cmd.Set<uint64_t>(reply::id, offer.token).Set<uint8_t>(reply::accept, accept);
    return cmd;
}

namespace trade = ent::CTradeDeal;
namespace basket = ent::CTradeDealSide;
namespace fed = ent::CInviteToFederationAction;
namespace peace = ent::CPeaceOffer;
namespace glob = sdk::glob;
constexpr auto dealOffset = ent::CAbstractTradeDealAction::trade_deal;
constexpr auto peaceOffset = ent::COfferPeaceAction::peace_offer;
constexpr auto goalOffset = ent::CDeclareWarAction::attacker_war_goal;
constexpr auto agreementOffset = ent::CProposeAgreementAction::agreement - 0x10; // serializer subobject
constexpr auto termsOffset = agreementOffset + ent::CAgreement::term_data;
constexpr auto presetOffset = 0x70; // CAgreementTermData::agreement_preset

json tradeSide(Address side) {
    auto& game = GameState::Get();
    auto table = [&](ptrdiff_t offset) { return game.ResourceTableJson((void*)(side + offset)); };
    json result = {{"country_id", read<uint32_t>(side + basket::country)},
                   {"resources", table(basket::resources)},
                   {"monthly", table(basket::monthly_resources)},
                   {"sensor_link", read<uint8_t>(side + basket::sensor_link) != 0}};
    for (auto [label, offset] : {std::pair{"systems", basket::system},
                                 {"fleets", basket::fleets},
                                 {"leaders", basket::leaders},
                                 {"join_wars", basket::join_war},
                                 {"leave_wars", basket::leave_war}}) {
        each(side + offset + sdk::rt::CPdxArray_data, 4,
             [&](Address ref) { result[label].push_back(read<uint32_t>(ref)); });
    }
    return result;
}

// IsValid checks the balances but can accept non-tradable resources like unity.
Catalog tradableResources() {
    Catalog result;
    for (const auto& [key, ptr] : catalog(glob::TGameDatabase_CStrategicResourceDatabase_pInstance))
        if (read<uint8_t>(ptr + build462::tradable)) result.emplace(key, ptr);
    return result;
}

void fillResources(Address field, const json& amounts, const Catalog& resources) {
    if (!amounts.is_object()) throw std::runtime_error("Expected a resource map");
    if (amounts.empty()) return;
    auto& names = GameState::Get().ResourceNames();
    Address table = read<Address>(field);
    auto count = read<uint32_t>(table + 12);
    auto data = read<Address>(table);
    if (table != field + 8 || !data || count != names.size())
        throw std::runtime_error("Unexpected resource table");
    for (auto& [name, amount] : amounts.items()) {
        auto it = std::find(names.begin(), names.end(), name);
        if (!resources.count(name) || it == names.end() || !amount.is_number_integer() ||
            amount.get<uint64_t>() < 1 || amount.get<uint64_t>() > 1000000)
            throw std::runtime_error("Invalid resource or quantity: " + name);
        set(data + (it - names.begin()) * 8, amount.get<int64_t>() * scale);
    }
}

void fillSide(Address side, uint32_t who, uint32_t other, const json& p, const Catalog& resources) {
    if (read<uint32_t>(side + basket::country) != who || read<uint32_t>(side + basket::recipient) != other)
        throw std::runtime_error("Unexpected trade partners");
    fillResources(side + basket::resources, p.value("resources", json::object()), resources);
    fillResources(side + basket::monthly_resources, p.value("monthly", json::object()), resources);
    set<uint8_t>(side + basket::sensor_link, p.value("sensor_link", false));
}

json agreementInfo(Address terms) {
    json result = {{"preset", keyOf(read<Address>(terms + presetOffset))}, {"terms", json::object()}};
    each(terms + 8, 16, [&](Address pair) {
        auto key = keyOf(read<Address>(pair));
        result["terms"][key] = keyOf(read<Address>(pair + 8));
    });
    result["contributions"] = json::object();
    each(terms + 0x20, 16, [&](Address entry) {
        result["contributions"][keyOf(read<Address>(entry))] = 100.0 * read<int64_t>(entry + 8) / scale;
    });
    return result;
}

bool subjectAction(const std::string& key) {
    return key == "action_demand_subjugation" || key == "action_ask_to_become_subjugated" ||
           key == "action_negotiate_existing_agreement";
}

json details(Address a, const std::string& key) {
    if (key == "action_offer_trade_deal" || key == "action_accept_trade_deal_vote") {
        auto deal = a + dealOffset;
        return {{"give", tradeSide(deal + trade::first)},
                {"receive", tradeSide(deal + trade::second)},
                {"years", read<int32_t>(deal + trade::length)}};
    }
    if (key == "action_offer_peace") {
        auto status = read<uint32_t>(a + peaceOffset + peace::status);
        return {{"war_id", read<uint32_t>(a + peaceOffset + peace::war)},
                {"outcome", status < peaceTerms.size() ? peaceTerms[status] : "unknown"}};
    }
    if (key == "action_declare_war") return {{"war_goal", keyOf(read<Address>(a + goalOffset + goal::type))}};
    if (key == "action_invite_to_federation")
        return {{"federation_type", keyOf(read<Address>(a + fed::federation_type))},
                {"name", PersistentNameText((void*)(a + fed::name))}};
    if (key == "action_vote_for_federation_law")
        return {{"law", keyOf(read<Address>(a + ent::CVoteForFederationLawAction::law))}};
    if (key == "action_vote_for_federation_type")
        return {{"federation_type", keyOf(read<Address>(a + ent::CVoteForFederationTypeAction::federation_type))},
                {"name", PersistentNameText((void*)(a + ent::CVoteForFederationTypeAction::name))}};
    if (subjectAction(key)) {
        auto result = agreementInfo(a + termsOffset);
        result["overlord_id"] = read<uint32_t>(a + agreementOffset + ent::CAgreement::owner);
        result["subject_id"] = read<uint32_t>(a + agreementOffset + ent::CAgreement::target);
        return result;
    }
    return json::object();
}

struct NameAssignment {
    Address dest;
    const std::string* text;
};
void assignName(void* context, void*) {
    auto& a = *static_cast<NameAssignment*>(context);
    auto assign = (void* (*)(void*, const char*, size_t))(CommandBuilder::Get().Base() + sdk::fn::CString_Assign);
    assign((void*)(a.dest + ent::CPersistentName::key - sdk::rt::CString_text), a.text->data(), a.text->size());
    set<uint8_t>(a.dest + ent::CPersistentName::literal, 1);
}

void setName(Address dest, const std::string& name) {
    if (name.empty() || name.size() > 128 || name.find_first_of("\r\n\0", 0, 3) != std::string::npos)
        throw std::runtime_error("A federation needs a name up to 128 UTF-8 bytes");
    NameAssignment a{dest, &name};
    if (!CommandBuilder::Get().CallGuarded(assignName, &a)) throw std::runtime_error("Name assignment failed");
}

json keys(const Catalog& types) {
    json result = json::array();
    for (auto& [key, ptr] : types) result.push_back(key);
    return result;
}

// These functions are from the war overview and agreement editor on 4.6.2.
// Keep the build check in Diplomacy and AddDiplomaticAttention until revalidated.
namespace build462 {
constexpr Address makePeace = 0xAD7420;          // (COfferPeaceAction*, overview option, CWar*)
constexpr Address assignTerms = 0x88EFD0;        // CAgreementTermData::operator=
constexpr Address selectTerm = 0x88F310;         // (term data, term, value)
constexpr Address setContribution = 0x88F380;    // also updates the resource tables
constexpr Address agreementDatabase = 0x335A0E8; // TPdxRef<CAgreement>::_pDatabase
constexpr Address makeLawVote = 0xADC670;
constexpr Address makeTypeVote = 0x16CF780;
constexpr auto presetTerms = 0x80;
constexpr auto parentTerm = 0x80;
} // namespace build462

struct PeaceRequest {
    Address out;
    int choice;
    Address conflict;
};
void createPeace(void* context, void*) {
    auto& r = *static_cast<PeaceRequest*>(context);
    auto make = (void* (*)(Address, int, Address))(CommandBuilder::Get().Base() + build462::makePeace);
    make(r.out, r.choice, r.conflict);
}

json offerPeace(const War& w, uint32_t player, const json& p) {
    auto name = p.at("outcome").get<std::string>();
    auto it = std::find(peaceTerms.begin(), peaceTerms.end(), name);
    if (it == peaceTerms.end()) throw std::runtime_error("Unknown peace outcome");
    // The UI option numbers differ from the serialized CPeaceOffer::status.
    constexpr std::array<int, 3> choices{2, 3, 1};
    auto index = it - peaceTerms.begin();
    auto& builder = CommandBuilder::Get();
    auto cmd = builder.Create(sdk::cmd::diplo_action_propose_command::kSpec);
    if (!cmd) throw std::runtime_error(cmd.error());
    auto a = (Address)builder.EngineAlloc(peaceOffset + peace::status + sizeof(uint32_t));
    PeaceRequest ctx{a, choices[index], w.object};
    if (!a || !builder.CallGuarded(createPeace, &ctx))
        throw std::runtime_error("Game could not construct peace offer");
    cmd.Set<Address>(actionPayload, a);
    auto offer = a + peaceOffset;
    if (read<uint32_t>(offer + peace::actor) != player ||
        read<uint32_t>(offer + peace::recipient) != w.opponent() || read<uint32_t>(offer + peace::war) != w.ref ||
        read<uint32_t>(offer + peace::status) != index || actionKey(a) != "action_offer_peace")
        throw std::runtime_error("Unexpected peace terms or participants");
    return finish(cmd, p, {{"war_id", w.ref}, {"country_id", w.opponent()}, {"outcome", name}});
}

struct TermEdit {
    Address terms, source;
    std::vector<std::pair<Address, Address>> choices;
    std::vector<std::pair<Address, int64_t>> contributions;
};

void applyTerms(void* context, void*) {
    auto& edits = *static_cast<TermEdit*>(context);
    auto base = CommandBuilder::Get().Base();
    auto assign = (void* (*)(Address, Address))(base + build462::assignTerms);
    auto select = (void (*)(Address, Address, Address))(base + build462::selectTerm);
    auto contribute = (void (*)(Address, Address, int64_t))(base + build462::setContribution);
    if (edits.source) assign(edits.terms, edits.source);
    for (auto [key, value] : edits.choices) select(edits.terms, key, value);
    for (auto [key, rate] : edits.contributions) contribute(edits.terms, key, rate);
}

Catalog visiblePresets() {
    Catalog result;
    for (const auto& [key, ptr] : catalog(glob::TGameDatabase_CAgreementPresetDatabase_pInstance))
        if (!read<uint8_t>(ptr + build462::hiddenPreset)) result.emplace(key, ptr);
    // These two definitions have "potential = { always = no }" in 4.6.2.
    // Command validation alone can still allow the script-only choices.
    result.erase("preset_nomad_tributary");
    return result;
}

Catalog federationTypes() {
    auto result = catalog(glob::TGameDatabase_CFederationTypeDatabase_pInstance);
    result.erase("imperial_loyalists_federation");
    return result;
}

json subjectOptions() {
    json result = json::object();
    for (auto& [key, v] : catalog(glob::TGameDatabase_CAgreementTermValueDatabase_pInstance)) {
        auto parent = read<Address>(v + build462::parentTerm);
        if (!parent || read<uint8_t>(parent + build462::hiddenTerm)) continue;
        auto term = keyOf(parent);
        if (!term.empty()) result[term].push_back(key);
    }
    return result;
}

void configureSubject(Address a, const json& p) {
    auto presets = visiblePresets();
    auto values = catalog(glob::TGameDatabase_CAgreementTermValueDatabase_pInstance);
    TermEdit edit{a + termsOffset, 0};
    auto preset = p.value("preset", std::string());
    if (!preset.empty()) {
        auto definition = lookup(presets, preset);
        edit.source = definition + build462::presetTerms;
        if (read<Address>(edit.source + presetOffset) != definition)
            throw std::runtime_error("Invalid agreement preset");
    }
    if (p.at("action") == "action_negotiate_existing_agreement") {
        auto owner = read<uint32_t>(a + agreementOffset + ent::CAgreement::owner);
        auto subject = read<uint32_t>(a + agreementOffset + ent::CAgreement::target);
        bool found = false;
        objects(build462::agreementDatabase, 8, [&](Address ag, uint32_t) {
            if (read<uint32_t>(ag + ent::CAgreement::owner) != owner ||
                read<uint32_t>(ag + ent::CAgreement::target) != subject ||
                read<uint32_t>(ag + ent::CAgreement::active_status) != 0)
                return;
            if (!edit.source) edit.source = ag + ent::CAgreement::term_data;
            found = true;
        });
        if (!found) throw std::runtime_error("No matching active subject agreement");
    }
    auto selections = p.value("terms", json::object());
    auto rates = p.value("contributions", json::object());
    if (!rates.is_object() || !selections.is_object()) throw std::runtime_error("Expected term maps");
    if (!edit.source) throw std::runtime_error("Choose a subject preset");
    for (auto& [term, key] : selections.items()) {
        auto value = lookup(values, key);
        auto parent = read<Address>(value + build462::parentTerm);
        if (!parent || read<uint8_t>(parent + build462::hiddenTerm) || term == "resource_subsidies" ||
            keyOf(parent) != term)
            throw std::runtime_error("Invalid selection for term " + term);
        edit.choices.emplace_back(parent, value);
    }
    for (auto& [key, amount] : rates.items()) {
        auto value = lookup(values, key);
        if (keyOf(read<Address>(value + build462::parentTerm)) != "resource_subsidies" ||
            !amount.is_number_integer() || amount < -75 || amount > 75 || amount.get<int>() % 15 != 0)
            throw std::runtime_error("Invalid contribution (percent in steps of 15): " + key);
        edit.contributions.emplace_back(value, amount.get<int>() * scale / 100);
    }
    if (!CommandBuilder::Get().CallGuarded(applyTerms, &edit))
        throw std::runtime_error("Could not set agreement terms");
}

Address ownFederation(Address country) {
    auto id = read<uint32_t>(country + ent::CCountry::federation);
    Address result = 0;
    if (id != invalid)
        objects(sdk::db::CFederation, sdk::rt::CFederation_id, [&](Address f, uint32_t n) {
            if (n == id) result = f;
        });
    return result;
}

json relationships(Address country, uint32_t player) {
    json result = {{"player_id", player}, {"federation", nullptr}, {"agreements", json::array()}};
    objects(build462::agreementDatabase, 8, [&](Address obj, uint32_t ref) {
        auto owner = read<uint32_t>(obj + ent::CAgreement::owner);
        auto subject = read<uint32_t>(obj + ent::CAgreement::target);
        if ((player != owner && player != subject) || read<uint32_t>(obj + ent::CAgreement::active_status) != 0)
            return;
        auto info = agreementInfo(obj + ent::CAgreement::term_data);
        info["overlord_id"] = owner;
        info["subject_id"] = subject;
        info["agreement_id"] = ref;
        result["agreements"].push_back(std::move(info));
    });
    if (auto f = ownFederation(country)) {
        namespace F = ent::CFederation;
        json members = json::array();
        each(f + F::members + sdk::rt::CPdxArray_data, 4,
             [&](Address entry) { members.push_back(read<uint32_t>(entry)); });
        auto progression = read<Address>(f + F::federation_progression);
        result["federation"] = {
            {"name", PersistentNameText((void*)(f + F::name))},
            {"federation_type",
             progression ? keyOf(read<Address>(progression + ent::CFederationProgression::federation_type)) : ""},
            {"leader_id", read<uint32_t>(f + F::leader)},
            {"members", members},
            {"federation_id", read<uint32_t>(f + sdk::rt::CFederation_id)}};
    }
    return result;
}

struct Ballot {
    Address out, country, leader, option;
    bool law;
};
void createBallot(void* context, void*) {
    auto& c = *static_cast<Ballot*>(context);
    auto base = CommandBuilder::Get().Base();
    if (c.law) {
        auto make = (void* (*)(Address, Address, Address, Address))(base + build462::makeLawVote);
        make(c.out, c.country, c.leader, c.option);
    } else {
        auto make = (void* (*)(Address, Address, Address))(base + build462::makeTypeVote);
        make(c.out, c.option, 0);
    }
}

json proposeBallot(Address country, const json& p) {
    auto f = ownFederation(country);
    if (!f) throw std::runtime_error("You are not in a federation");
    auto leaderId = read<uint32_t>(f + ent::CFederation::leader);
    Address leader = 0;
    objects(sdk::db::CCountry, sdk::rt::CCountry_id, [&](Address c, uint32_t ref) {
        if (ref == leaderId) leader = c;
    });
    if (!leader) throw std::runtime_error("No federation leader");
    bool law = p.at("mode") == "law";
    auto options = law ? catalog(glob::TGameDatabase_CFederationLawDatabase_pInstance) : federationTypes();
    auto option = lookup(options, p.at(law ? "law" : "federation_type"));
    auto& builder = CommandBuilder::Get();
    auto cmd = builder.Create(sdk::cmd::diplo_action_propose_command::kSpec);
    if (!cmd) throw std::runtime_error(cmd.error());
    auto a = (Address)builder.EngineAlloc(law ? 0x58 : 0xB0);
    Ballot ctx{a, country, leader, option, law};
    if (!a || !builder.CallGuarded(createBallot, &ctx)) throw std::runtime_error("Could not construct ballot");
    cmd.Set<Address>(actionPayload, a);
    auto key = actionKey(a);
    if (key != (law ? "action_vote_for_federation_law" : "action_vote_for_federation_type") ||
        read<uint32_t>(a + action::actor) != read<uint32_t>(country + sdk::rt::CCountry_id))
        throw std::runtime_error("Unexpected federation ballot");
    if (!law) setName(a + ent::CVoteForFederationTypeAction::name, p.at("name"));
    return finish(cmd, p, {{"action", key}, {"details", details(a, key)}});
}

} // namespace

void ContactsManager::AddDiplomaticAttention(json& out) {
    out["pending_diplomacy"] = json::array();
    out["pending_war_goals"] = json::array();
    try {
        auto& builder = CommandBuilder::Get();
        if (!builder.SdkMatchesExe() || builder.ExeTimestamp() != build462::timestamp) return;
        auto idler = reinterpret_cast<Address>(GameState::Get().GetInGameIdler());
        if (!idler || read<uint8_t>(idler + sdk::rt::CGameIdler_is_multiplayer)) return;
        auto c = reinterpret_cast<Address>(GetPlayerCountry());
        if (!c) return;
        auto player = read<uint32_t>(c + sdk::rt::CCountry_id);
        for (auto& item : inbox(c, player)) out["pending_diplomacy"].push_back(offerInfo(item));
        for (const auto& w : wars(player)) {
            if (!w.attacking && w.leader(player) && !read<uint8_t>(w.object + war::have_defender_war_goal))
                out["pending_war_goals"].push_back(w.ref);
        }
    } catch (const std::exception& ex) {
        LOGF("[DIPLOMACY] %s", ex.what());
    }
}

json ContactsManager::Diplomacy(const std::string& method, const json& p) try {
    auto& builder = CommandBuilder::Get();
    if (!builder.SdkMatchesExe() || builder.ExeTimestamp() != build462::timestamp)
        throw std::runtime_error("Diplomacy requires the supported Stellaris 4.6.2 build");
    auto country = reinterpret_cast<Address>(GetPlayerCountry());
    if (!country) throw std::runtime_error("No local player empire");
    auto player = read<uint32_t>(country + sdk::rt::CCountry_id);
    const auto idler = reinterpret_cast<Address>(GameState::Get().GetInGameIdler());
    if (!idler || read<uint8_t>(idler + sdk::rt::CGameIdler_is_multiplayer))
        throw std::runtime_error("Open a single-player campaign");

    if (method == "get_diplomatic_inbox" || method == "respond_to_diplomacy") {
        json rows = json::array();
        for (auto& offer : inbox(country, player)) {
            auto row = offerInfo(offer);
            if (method == "respond_to_diplomacy") {
                if (p.at("offer_id") != row["offer_id"]) continue;
                if (id(p, "sender_id") != offer.sender || p.at("action") != row["action"] ||
                    p.at("kind") != row["kind"])
                    throw std::runtime_error("Offer has changed. Refresh the inbox");
                bool accept = p.at("accept").get<bool>();
                auto cmd = response(offer, player, accept);
                row["accept"] = accept;
                return finish(cmd, p, row);
            }
            row["details"] = details(offer.object, row["action"].get<std::string>());
            for (bool yes : {true, false}) {
                auto cmd = response(offer, player, yes);
                std::string reason;
                bool ok = cmd.IsValid(&reason);
                row[yes ? "can_accept" : "can_reject"] = ok;
                if (!ok) row[yes ? "accept_reason" : "reject_reason"] = AlertManager::Get().CleanPdxString(reason);
            }
            rows.push_back(std::move(row));
        }
        if (method != "get_diplomatic_inbox") throw std::runtime_error("No such pending offer for this player");
        return {{"player_id", player}, {"offers", rows}};
    }
    if (method == "get_diplomatic_options") {
        json options = json::object();
        auto group = p.value("group", "all");
        if (group == "all" || group == "subject") {
            options["term_values"] = subjectOptions();
            options["subject_presets"] = keys(visiblePresets());
        }
        if (group == "all" || group == "federation") {
            options["federation_types"] = keys(federationTypes());
            options["federation_laws"] = keys(catalog(glob::TGameDatabase_CFederationLawDatabase_pInstance));
        }
        if (group == "all" || group == "trade") options["resources"] = keys(tradableResources());
        if (options.empty()) throw std::runtime_error("Unknown diplomacy group");
        return options;
    }
    if (method == "get_relationships") return relationships(country, player);
    if (method == "propose_federation") {
        auto mode = p.at("mode").get<std::string>();
        if (mode == "law" || mode == "change_type") return proposeBallot(country, p);
        if (mode != "invite" && mode != "form") throw std::runtime_error("Unknown federation action");
        if ((mode == "invite") != (ownFederation(country) != 0))
            throw std::runtime_error("Use form to create a federation, invite to add a member");
    }
    auto conflicts = wars(player);
    if (method == "get_wars") {
        json rows = json::array();
        for (auto& w : conflicts) rows.push_back(warInfo(w, player));
        return {{"player_id", player}, {"wars", rows}};
    }

    bool defender = method == "set_defender_war_goal" || (method == "get_war_goals" && p.contains("war_id"));
    bool endWar = method == "offer_peace";
    uint32_t target = invalid, warId = invalid;
    if (defender || endWar) {
        warId = id(p, "war_id");
        for (auto& w : conflicts)
            if (w.ref == warId) {
                if (!w.leader(player)) throw std::runtime_error("Only the war leader can do that");
                if (endWar) return offerPeace(w, player, p);
                if (defender && (w.attacking || read<uint8_t>(w.object + war::have_defender_war_goal)))
                    throw std::runtime_error("No defensive war goal is pending");
                target = w.opponent();
            }
        if (target == invalid) throw std::runtime_error("Unknown or ended player war");
    } else {
        target = id(p, "country_id");
        if (target == player) throw std::runtime_error("Choose a different empire");
        auto contacts = GetContactsInfo("all");
        bool known = false;
        for (auto& e : contacts.at("empires"))
            if (e.at("country_id") == target) known = true;
        if (!known) throw std::runtime_error("No communications with that empire. Refresh stellaris_get_contacts");
    }

    const auto actions = catalog(glob::TGameDatabase_CDiplomaticActionTypeDatabase_pInstance);
    auto prepare = [&](const std::string& key, Address& a) {
        auto cmd = builder.Create(sdk::cmd::diplo_action_propose_command::kSpec);
        if (!cmd) throw std::runtime_error(cmd.error());
        bool shown = false;
        a = (Address)NewAction((void*)lookup(actions, key), target, &shown);
        if (!a) throw std::runtime_error("Game cannot create " + key + " toward that empire");
        cmd.Set<Address>(actionPayload, a);
        if (actionKey(a) != key || read<uint32_t>(a + action::actor) != player ||
            read<uint32_t>(a + action::recipient) != target)
            throw std::runtime_error("Unexpected diplomacy action or participants");
        if (!shown) throw std::runtime_error(key + " is not offered toward that empire");
        return cmd;
    };

    if (method == "get_war_goals" || method == "declare_war" || defender) {
        auto goals = catalog(glob::TGameDatabase_CWarGoalTypeDatabase_pInstance);
        auto makeGoal = [&](Address type) {
            if (defender) {
                namespace d = sdk::cmd::diplo_action_set_defender_war_goal_command;
                auto cmd = builder.Create(d::kSpec);
                if (!cmd) throw std::runtime_error(cmd.error());
                cmd.Set<uint32_t>(d::country, player).Set<uint32_t>(d::war, warId);
                fillGoal((Address)cmd.get() + d::defender_war_goal, type, player, target, warId);
                return cmd;
            }
            Address a;
            auto cmd = prepare("action_declare_war", a);
            fillGoal(a + goalOffset, type, player, target, invalid);
            return cmd;
        };
        json result = {{"country_id", target}, {"side", defender ? "defender" : "attacker"}};
        if (defender) result["war_id"] = warId;
        if (method == "get_war_goals") {
            result["goals"] = json::array();
            for (auto& [key, type] : goals) {
                auto cmd = makeGoal(type);
                std::string reason;
                if (cmd.IsValid(&reason))
                    result["goals"].push_back(key);
                else if (p.value("include_unavailable", false))
                    result["unavailable"][key] = AlertManager::Get().CleanPdxString(reason);
            }
            return result;
        }
        auto key = p.at("war_goal").get<std::string>();
        auto cmd = makeGoal(lookup(goals, key));
        result["war_goal"] = key;
        return finish(cmd, p, result);
    }

    std::string key;
    if (method == "offer_trade")
        key = "action_offer_trade_deal";
    else if (method == "propose_federation")
        key = "action_invite_to_federation";
    else if (method == "propose_subject_agreement") {
        key = p.at("action").get<std::string>();
        if (!subjectAction(key)) throw std::runtime_error("Invalid subject action");
    }
    if (key.empty()) throw std::runtime_error("Unknown diplomacy operation");
    Address a;
    auto cmd = prepare(key, a);
    if (method == "offer_trade") {
        auto deal = a + dealOffset;
        auto give = p.value("give", json::object());
        auto receive = p.value("receive", json::object());
        bool recurring = !give.value("monthly", json::object()).empty() ||
                         !receive.value("monthly", json::object()).empty() || give.value("sensor_link", false) ||
                         receive.value("sensor_link", false);
        auto duration = p.value("years", recurring ? 10 : 0);
        if ((recurring && (duration < 10 || duration > 30)) || (!recurring && duration != 0))
            throw std::runtime_error("Use 10-30 years for recurring trades only");
        if (!recurring && give.value("resources", json::object()).empty() &&
            receive.value("resources", json::object()).empty())
            throw std::runtime_error("Empty trade");
        auto resources = tradableResources();
        fillSide(deal + trade::first, player, target, give, resources);
        fillSide(deal + trade::second, target, player, receive, resources);
        set<int32_t>(deal + trade::length, duration);
    } else if (method == "propose_federation") {
        if (p.at("mode") == "form") {
            auto types = federationTypes();
            set(a + fed::federation_type, lookup(types, p.at("federation_type")));
            setName(a + fed::name, p.at("name"));
        }
    } else {
        configureSubject(a, p);
    }
    return finish(cmd, p, {{"country_id", target}, {"action", key}, {"details", details(a, key)}});
} catch (const std::exception& ex) {
    return {{"error", ex.what()}, {"posted", false}};
}

} // namespace bridge
