#include "resident_barter.hpp"

#include "borough_barter.hpp"
#include "guest_item.hpp"
#include "host_resume.hpp"
#include "npc_barter.hpp"
#include "npc_barter_view.hpp"
#include "resident_wallet.hpp"
#include "stock_trade_menu.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <deque>
#include <exception>
#include <format>
#include <initializer_list>
#include <limits>
#include <optional>

#include <Unreal/FWeakObjectPtr.hpp>
#include <Unreal/UnrealInitializer.hpp>

namespace
{
    namespace U = RC::Unreal;
    namespace barter = silverfish::borough_barter;
    namespace npc = silverfish::npc_barter;
    namespace resident = silverfish::native_resident_barter;
    namespace observation = silverfish::session_observation;

    struct Receipt
    {
        U::FWeakObjectPtr save;
        std::string operation;
        std::array<std::string, 5> proposal;
        barter::NpcBarterResult result;
    };

    thread_local std::deque<Receipt> receipts;
    constexpr std::size_t receipt_limit = 64;

    struct TransientTrader
    {
        U::FWeakObjectPtr owner, trader;
        std::string alias;
        barter::NpcBarterGuid id;
    };

    struct TransientStock
    {
        U::FWeakObjectPtr world, driver;
        std::string generation, scope;
        std::deque<TransientTrader> entries;
    };

    thread_local TransientStock transient_stock;
    thread_local std::uint64_t transient_sequence{};
    constexpr std::size_t transient_limit = 512;

    std::optional<barter::NpcBarterGuid> transient_id(const silverfish::native_host_resume::OrdinaryObservation& host,
        U::UWorld* world, U::UObject* owner, U::UObject* trader, std::string_view alias, bool catalog)
    {
        // Only an exact already-resolved resident NPC marker can authorize transient stock.
        if (!alias.starts_with("npc:") || !npc::live(owner) || !npc::live(trader) ||
            !host.connection || host.generation.empty() || host.scope.empty()) return {};
        auto* driver = host.connection->driver;
        if (transient_stock.world.Get() != world || transient_stock.driver.Get() != driver ||
            transient_stock.generation != host.generation || transient_stock.scope != host.scope)
            transient_stock = {world, driver, std::string{host.generation}, std::string{host.scope}, {}};

        auto& entries = transient_stock.entries;
        std::erase_if(entries, [](const TransientTrader& entry) {
            auto* actor = entry.owner.Get();
            auto* stock = entry.trader.Get();
            return !npc::live(actor) || !npc::live(stock) || npc::child(actor, STR("BarterRef")) != stock;
        });
        const auto found = std::ranges::find_if(entries, [&](const TransientTrader& entry) {
            return entry.alias == alias && entry.owner.Get() == owner && entry.trader.Get() == trader;
        });
        if (found != entries.end()) return found->id;
        if (!catalog || entries.size() >= transient_limit || transient_sequence == std::numeric_limits<std::uint64_t>::max())
            return {};

        // Keep the token stable across menu closes and guest reconnects. It is never written to the stock actor.
        const auto serial = ++transient_sequence;
        const barter::NpcBarterGuid id{0x5346434F, 0x42415254, static_cast<std::uint32_t>(serial >> 32),
            static_cast<std::uint32_t>(serial)};
        return entries.emplace_back(TransientTrader{owner, trader, std::string{alias}, id}).id;
    }

    std::optional<barter::NpcBarterGuid> parse_guid(std::string_view text)
    {
        if (text.size() != 32 || !std::ranges::all_of(text, [](char byte) {
            return (byte >= '0' && byte <= '9') || (byte >= 'A' && byte <= 'F');
        })) return {};
        barter::NpcBarterGuid guid{};
        for (std::size_t index = 0; index < guid.size(); ++index)
        {
            const auto word = text.substr(index * 8, 8);
            if (std::from_chars(word.data(), word.data() + word.size(), guid[index], 16).ec != std::errc{})
                return {};
        }
        return guid == barter::NpcBarterGuid{} ? std::nullopt : std::optional{guid};
    }

    std::string guid_text(const barter::NpcBarterGuid& guid)
    {
        return std::format("{:08X}{:08X}{:08X}{:08X}", guid[0], guid[1], guid[2], guid[3]);
    }

    bool operation_id(std::string_view text)
    {
        return text.size() == 32 && std::ranges::all_of(text, [](char byte) {
            return (byte >= '0' && byte <= '9') || (byte >= 'a' && byte <= 'f');
        });
    }

    std::optional<barter::NpcBarterResult> read_receipt(U::UObject* save, std::span<const std::string_view> fields)
    {
        const auto prior = std::ranges::find_if(receipts, [save, operation = fields[6]](const Receipt& receipt) {
            return receipt.save.Get() == save && receipt.operation == operation;
        });
        if (prior == receipts.end()) return {};
        const std::array proposal{fields[5], fields[7], fields[8], fields[9], fields[10]};
        if (std::ranges::equal(prior->proposal, proposal)) return prior->result;
        return barter::NpcBarterResult{false, "barter_refused_operation_conflict", {}, 0, 0, {}};
    }

    barter::NpcBarterResult exchange(U::UObject* pawn, U::UObject* save, U::UObject* canonical, U::UObject* trader,
        bool reserved, std::span<const std::string_view> fields, std::optional<barter::NpcBarterGuid> transient)
    {
        const auto operation = fields[6], stock = fields[7], offered = fields[8], wanted = fields[9], payment = fields[10];
        const auto refuse = [](std::string_view reason) {
            return barter::NpcBarterResult{false, reason, {}, 0, 0, {}};
        };
        const auto guid = parse_guid(stock);
        const auto give = barter::parse_npc_barter_selection(offered);
        const auto receive = barter::parse_npc_barter_selection(wanted);
        int cash{};
        const auto end = payment.data() + payment.size();
        const auto parsed = std::from_chars(payment.data(), end, cash);
        if (!operation_id(operation) || !guid || !give || !receive || parsed.ec != std::errc{} ||
            parsed.ptr != end || cash < 0) return refuse("barter_refused_arguments");

        std::erase_if(receipts, [](const Receipt& receipt) { return !receipt.save.Get(); });
        const std::array proposal{fields[5], stock, offered, wanted, payment};
        if (const auto prior = read_receipt(save, fields)) return *prior;

        if (!trader) return refuse("barter_refused_merchant_unavailable");
        if (reserved) return refuse("barter_refused_host_is_trading");

        Receipt staged{save, std::string{operation}, {}, refuse("mutation_unverified_npc_barter_exchange")};
        for (std::size_t index = 0; index < proposal.size(); ++index) staged.proposal[index] = proposal[index];
        if (receipts.size() == receipt_limit) receipts.pop_front();
        auto& saved = receipts.emplace_back(std::move(staged));
        try { saved.result = barter::exchange_npc({pawn, save, canonical, trader, *guid, *give, *receive, cash, true, transient}); }
        catch (const std::exception&) {}
        if (saved.result.exchanged || saved.result.message.starts_with("mutation_unverified_")) return saved.result;
        const auto refused = saved.result.message;
        receipts.pop_back();
        return refuse(refused);
    }

    void columns(std::string& out, std::initializer_list<std::string_view> fields)
    {
        bool first = true;
        for (const auto field : fields)
        {
            if (!first) out.push_back('\t');
            out.append(field);
            first = false;
        }
        out.push_back('\n');
    }

    void catalog_body(std::string& out, const barter::NpcBarterCatalog& stock)
    {
        columns(out, {"catalog", guid_text(stock.stock_id), std::to_string(stock.cash), stock.accepts_cash ? "1" : "0",
            std::to_string(stock.seed), std::format("{}", stock.minimum_weapon_value), std::to_string(stock.items.size()),
            std::to_string(stock.preferences.size())});
        for (const auto& item : stock.items)
            columns(out, {"item", guid_text(item.guid), item.item_class, std::to_string(item.ammo),
                std::format("{}", item.weight), std::to_string(item.value), item.never_drop ? "1" : "0",
                std::format("{}", item.quote), item.row});
        for (const auto& pref : stock.preferences)
            columns(out, {"pref", pref.item_class, std::format("{}", pref.weight)});
    }

    void exchange_body(std::string& out, std::span<const std::string_view> fields, const barter::NpcBarterResult& result)
    {
        columns(out, {"exchange", fields[6], fields[7], std::to_string(result.wallet_before),
            std::to_string(result.wallet_after), std::to_string(result.transfers.size())});
        for (const auto& item : result.transfers)
        {
            const auto direction = item.direction == barter::NpcBarterDirection::from_guest ? "give" : "receive";
            columns(out, {"moved", direction, guid_text(item.source_guid), guid_text(item.transferred_guid), item.item_class,
                std::to_string(item.units), std::to_string(item.source_units), std::to_string(item.source_ammo),
                item.guest_row.empty() ? std::string_view{"-"} : std::string_view{item.guest_row}});
        }
    }

    template <std::size_t Count>
    std::optional<std::array<std::string_view, Count>> next_row(std::string_view& body)
    {
        const auto end = body.find('\n');
        if (end == body.npos) return {};
        auto row = body.substr(0, end);
        body.remove_prefix(end + 1);
        std::array<std::string_view, Count> fields;
        for (std::size_t index = 0; index < Count; ++index)
        {
            const auto tab = row.find('\t');
            if ((tab == row.npos) != (index == Count - 1)) return {};
            fields[index] = row.substr(0, tab);
            if (tab != row.npos) row.remove_prefix(tab + 1);
        }
        return fields;
    }

    template <typename T>
    bool number(std::string_view text, T& result)
    {
        if (text.empty()) return false;
        const auto end = text.data() + text.size();
        const auto parsed = std::from_chars(text.data(), end, result);
        return parsed.ec == std::errc{} && parsed.ptr == end;
    }

    bool toggle(std::string_view field, bool& value)
    {
        if (field != "0" && field != "1") return false;
        value = field == "1";
        return true;
    }

    std::optional<barter::NpcBarterCatalog> parse_catalog(std::string_view body)
    {
        const auto header = next_row<8>(body);
        if (!header || (*header)[0] != "catalog") return {};
        const auto& fields = *header;
        const auto guid = parse_guid(fields[1]);
        barter::NpcBarterCatalog catalog;
        unsigned items{}, preferences{};
        if (!guid || !number(fields[2], catalog.cash) || !toggle(fields[3], catalog.accepts_cash) ||
            !number(fields[4], catalog.seed) || !number(fields[5], catalog.minimum_weapon_value) ||
            !number(fields[6], items) || items > 128 || !number(fields[7], preferences) || preferences > 256) return {};
        catalog.stock_id = *guid;
        catalog.items.reserve(items);
        catalog.preferences.reserve(preferences);
        for (unsigned index = 0; index < items; ++index)
        {
            const auto row = next_row<9>(body);
            if (!row || (*row)[0] != "item" || (*row)[2].empty() || (*row)[2].size() > 512 ||
                (*row)[8].empty() || (*row)[8].size() > 8192) return {};
            const auto id = parse_guid((*row)[1]);
            barter::NpcBarterOffer item{};
            if (!id || !number((*row)[3], item.ammo) || !number((*row)[4], item.weight) ||
                !number((*row)[5], item.value) || !toggle((*row)[6], item.never_drop) ||
                !number((*row)[7], item.quote)) return {};
            item.guid = *id;
            item.item_class = (*row)[2];
            item.row = (*row)[8];
            catalog.items.push_back(std::move(item));
        }
        for (unsigned index = 0; index < preferences; ++index)
        {
            const auto row = next_row<3>(body);
            barter::NpcBarterPreference pref{};
            if (!row || (*row)[0] != "pref" || (*row)[1].empty() || (*row)[1].size() > 512 ||
                !number((*row)[2], pref.weight)) return {};
            pref.item_class = (*row)[1];
            catalog.preferences.push_back(std::move(pref));
        }
        return body.empty() ? std::optional{std::move(catalog)} : std::nullopt;
    }

    std::optional<barter::NpcBarterResult> parse_exchange(std::string_view body, std::string_view stock)
    {
        const auto header = next_row<6>(body);
        if (!header || (*header)[0] != "exchange") return {};
        const auto& fields = *header;
        barter::NpcBarterResult result;
        unsigned count{};
        if (!operation_id(fields[1]) || fields[2] != stock || !number(fields[3], result.wallet_before) ||
            !number(fields[4], result.wallet_after) || !number(fields[5], count) || !count || count > 24 ||
            result.wallet_after < 0 || result.wallet_after > result.wallet_before) return {};
        result.transfers.reserve(count);
        for (unsigned index = 0; index < count; ++index)
        {
            const auto row = next_row<9>(body);
            if (!row || (*row)[0] != "moved" || ((*row)[1] != "receive" && (*row)[1] != "give") ||
                (*row)[4].empty() || (*row)[4].size() > 512 || (*row)[8].size() > 8192) return {};
            const auto source = parse_guid((*row)[2]), destination = parse_guid((*row)[3]);
            barter::NpcBarterTransfer item{};
            if (!source || !destination || !number((*row)[5], item.units) || !number((*row)[6], item.source_units) ||
                !number((*row)[7], item.source_ammo) || item.units <= 0 || item.units > item.source_units) return {};
            item.direction = (*row)[1] == "receive" ? barter::NpcBarterDirection::to_guest :
                barter::NpcBarterDirection::from_guest;
            item.source_guid = *source;
            item.transferred_guid = *destination;
            item.item_class = (*row)[4];
            if ((*row)[8] != "-") item.guest_row = (*row)[8];
            result.transfers.push_back(std::move(item));
        }
        result.exchanged = true;
        return body.empty() ? std::optional{std::move(result)} : std::nullopt;
    }
}

std::string resident::dispatch(U::UWorld* world, bool catalog, std::span<const std::string_view> fields)
{
    namespace access = silverfish::stock_trade_menu;
    const std::size_t required = catalog ? 6 : 11;
    if (!U::IsInGameThreadRaw() || (fields.size() != required && fields.size() != required + 1)) return {};
    const auto reply = [&](std::string_view error) {
        std::string row;
        columns(row, {"native-resident-barter-reply", "1", fields[0], catalog ? "catalog" : "exchange",
            fields[2], fields[3], fields[4], fields[5], error.empty() ? "accepted" : "error",
            error.empty() ? std::string_view{"-"} : error});
        return row;
    };
    const bool recovering = !catalog && fields.size() > required && fields.back() == "recover";
    std::uint64_t screen{};
    if (fields.size() > required && !recovering)
    {
        const auto input = fields.back();
        const auto [next, error] = std::from_chars(input.data(), input.data() + input.size(), screen);
        if (error != std::errc{} || next != input.data() + input.size() || !screen || screen > access::max_sequence)
            return reply("barter_refused_arguments");
    }
    const auto host = world && observation::world_package(world) == fields[2] ?
        silverfish::native_host_resume::observe_ordinary(world, std::nullopt) : std::nullopt;
    if (!host || host->phase != observation::Phase::hosting || !host->roster || !host->connection ||
        host->connection->pawns.empty()) return reply("barter_refused_guest_scope");

    auto* canonical = host->connection->pawns.front().save;
    if (recovering)
    {
        if (!operation_id(fields[6])) return reply("barter_refused_arguments");
        auto* save = silverfish::native_host_guest_save::find_retained(*host->roster, canonical, host->scope, fields[4]);
        if (!save) return reply("barter_refused_guest_scope");
        const auto result = read_receipt(save, fields);
        if (!result) return reply("barter_refused_receipt_unavailable");
        if (!result->exchanged) return reply(result->message);
        const auto wallet = silverfish::resident_wallet::Wallet::read_balances(canonical);
        if (!wallet) return reply("mutation_unverified_npc_barter_wallet");
        auto out = reply({});
        exchange_body(out, fields, *result);
        columns(out, {"wallet", std::to_string(wallet->cash)});
        return out;
    }

    const auto member = std::ranges::find(host->roster->guests, fields[3], &observation::RosterMember::pawn_name);
    auto* save = silverfish::native_host_guest_save::find_live(*host->roster, canonical, host->scope, fields[4], fields[3]);
    if (!save || member == host->roster->guests.end() || member->state != observation::RosterMemberState::ready)
        return reply("barter_refused_guest_scope");

    auto* owner = silverfish::native_guest_item::shared_npc_reference(fields[5], world);
    auto* trader = npc::child(owner, STR("BarterRef"));
    if (!owner || npc::linked_npc(trader, world) != owner) trader = nullptr;
    const bool reserved = trader && !access::available(
        *host->connection, member->pawn, trader, access::Kind::barter, screen, catalog);
    std::optional<barter::NpcBarterGuid> transient;
    if (auto* saving = npc::property<U::FBoolProperty>(trader, STR("Save"));
        saving && !saving->GetPropertyValueInContainer(trader))
    {
        transient = transient_id(*host, world, owner, trader, fields[5], catalog && !reserved);
        if (!transient && !reserved) return reply("barter_refused_merchant_unavailable");
    }

    if (catalog)
    {
        if (!trader) return reply("barter_refused_merchant_unavailable");
        if (reserved) return reply("barter_refused_host_is_trading");
        const auto result = barter::read_npc_catalog({member->pawn, save, canonical, trader, transient});
        auto out = reply(result.error);
        if (result.error.empty())
        {
            catalog_body(out, result.catalog);
            access::reserve(member->pawn, trader, access::Kind::barter, screen);
        }
        return out;
    }
    const auto result = exchange(member->pawn, save, canonical, trader, reserved, fields, transient);
    auto out = reply(result.exchanged ? std::string_view{} : result.message);
    if (result.exchanged) exchange_body(out, fields, result);
    return out;
}


std::string resident::dispatch_guest(U::UWorld* world, std::span<const std::string_view> fields, std::string_view body)
{
    namespace view = silverfish::native_npc_barter_view;
    if (!U::IsInGameThreadRaw()) return {};
    const bool paint = fields.size() == 8 && fields[1] == paint_action;
    const bool settle = fields.size() == 10 && fields[1] == settle_action;
    const bool refuse = fields.size() == 9 && fields[1] == refuse_action;
    const bool busy = fields.size() == 9 && fields[1] == busy_action;
    if (!paint && !settle && !refuse && !busy) return {};
    const auto session = fields[2], visit = fields[3], area = fields[4], scope = fields[5], owner = fields[7];
    std::uint64_t opened{}, confirmation{};
    std::string_view reason = "barter_view_invalid_scope";
    if (world && observation::world_package(world) == area && operation_id(session) && operation_id(visit) &&
        operation_id(scope) && number(fields[6], opened) && opened > 0 &&
        (paint || (busy && fields[8] == "-") || (number(fields[8], confirmation) && confirmation > opened)))
    {
        reason = "barter_view_invalid_body";
        if (paint)
        {
            if (const auto catalog = parse_catalog(body))
                reason = view::apply_catalog(world, session, visit, scope, opened, owner, *catalog);
        }
        else if (settle && parse_guid(fields[9]))
        {
            if (const auto settlement = parse_exchange(body, fields[9]))
                reason = view::apply_exchange(world, session, visit, scope, opened, confirmation, owner,
                    fields[9], *settlement);
        }
        else if ((refuse || busy) && body.empty())
            reason = view::refuse_exchange(world, session, visit, scope, opened, confirmation, owner, busy);
    }
    std::string reply;
    columns(reply, {"native-resident-barter-view-reply", "1", fields[0], session, visit, area, scope, fields[6], owner,
        paint ? "-" : fields[8], reason.empty() ? "accepted" : "error", reason.empty() ? "-" : reason});
    return reply;
}

void resident::clear_host()
{
    if (!U::IsInGameThreadRaw()) return;
    receipts.clear();
    silverfish::stock_trade_menu::listening = {};
}
