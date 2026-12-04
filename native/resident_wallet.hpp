#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <optional>
#include <string_view>

#include <Unreal/CoreUObject/UObject/Class.hpp>
#include <Unreal/CoreUObject/UObject/UnrealType.hpp>
#include <Unreal/FWeakObjectPtr.hpp>
#include <Unreal/NameTypes.hpp>
#include <Unreal/UnrealInitializer.hpp>
#include <Unreal/UObjectGlobals.hpp>

namespace silverfish::resident_wallet
{
    namespace U = RC::Unreal;

    inline constexpr std::int64_t max_counter = (std::int64_t{1} << 53) - 1;

    struct Balances { int cash, debt; };
    struct Counters { std::int64_t sequence{}, total{}; };

    struct GuestChange
    {
        std::string_view session, stream;
        std::int64_t sequence, total;
    };

    struct GuestStatus { int cash; std::optional<GuestChange> pending; };
    struct HostReportResult { std::string_view error; Counters accepted; int cash{}; };

    namespace detail
    {
        inline constexpr std::string_view schema_unavailable = "wallet_stock_flag_schema_unavailable";

        inline bool token(std::string_view value)
        {
            return value.size() == 32 && std::ranges::all_of(value, [](char c) {
                return (c >= 'a' && c <= 'f') || (c >= '0' && c <= '9');
            });
        }

        struct Token
        {
            std::array<char, 32> data{};
            std::string_view view() const { return {data.data(), data.size()}; }
            void assign(std::string_view text)
            {
                if (text.data() != data.data()) std::ranges::copy(text, data.begin());
            }
        };

        inline bool valid(Counters counters, std::int64_t minimum)
        {
            return counters.sequence >= minimum && counters.sequence <= max_counter &&
                counters.total >= -max_counter && counters.total <= max_counter;
        }

        inline int clamp_cash(std::int64_t value)
        {
            return static_cast<int>(std::clamp<std::int64_t>(value, std::numeric_limits<int>::min(),
                                                            std::numeric_limits<int>::max()));
        }

        inline const U::FName& cash_name()
        {
            static const U::FName name{STR("Player_Cash")};
            return name;
        }

        inline const U::FName& debt_name()
        {
            static const U::FName name{STR("Player_Debt")};
            return name;
        }

        class Flags
        {
            U::FScriptMap* rows{};
            U::FNameProperty* key{};
            U::FIntProperty* value{};
            U::FScriptMapLayout layout{};

            auto hash() const { return [this](const void* entry) { return key->GetValueTypeHash(entry); }; }
            auto equals() const { return [this](const void* a, const void* b) { return key->Identical(a, b); }; }

        public:
            bool bind(U::UObject* save)
            {
                if (!U::IsInGameThreadRaw() || !save || save->IsUnreachable() ||
                    save->HasAnyFlags(static_cast<U::EObjectFlags>(U::RF_ClassDefaultObject | U::RF_ArchetypeObject |
                        U::RF_BeginDestroyed | U::RF_FinishDestroyed))) return false;
                static thread_local U::FWeakObjectPtr stock_class;
                auto* type = stock_class.Get();
                if (!type)
                {
                    type = U::UObjectGlobals::StaticFindObject<U::UClass*>(nullptr, nullptr,
                        STR("/Game/Classes/Global/SaveGame_BP.SaveGame_BP_C"));
                    stock_class = type;
                }
                if (!type || save->GetClassPrivate() != type) return false;

                auto* map = U::CastField<U::FMapProperty>(save->GetPropertyByNameInChain(STR("Flags")));
                key = map ? U::CastField<U::FNameProperty>(map->GetKeyProp()) : nullptr;
                value = map ? U::CastField<U::FIntProperty>(map->GetValueProp()) : nullptr;
                if (!key || !value || map->GetArrayDim() != 1 || key->GetArrayDim() != 1 || value->GetArrayDim() != 1 ||
                    key->GetSize() != sizeof(U::FName) || value->GetSize() != sizeof(std::int32_t) ||
                    key->GetOffset_Internal() != 0 || !key->HasAnyPropertyFlags(U::CPF_HasGetValueTypeHash)) return false;
                layout = U::FScriptMap::GetScriptLayout(key->GetSize(), key->GetMinAlignment(), value->GetSize(), value->GetMinAlignment());
                if (layout.ValueOffset != value->GetOffset_Internal()) return false;
                rows = map->ContainerPtrToValuePtr<U::FScriptMap>(save);
                return rows->Num() >= 0 && rows->GetMaxIndex() >= rows->Num() &&
                    !cash_name().IsNone() && !debt_name().IsNone();
            }

            std::optional<int> read(const U::FName& name) const
            {
                const auto* entry = rows->FindValue(&name, layout, hash(), equals());
                return entry ? std::optional{value->GetPropertyValue(entry)} : std::nullopt;
            }

            bool write(const U::FName& name, std::optional<int> next) const
            {
                const auto index = rows->FindPairIndex(&name, layout, hash(), equals());
                if (index != U::INDEX_NONE)
                {
                    if (next) value->SetPropertyValueInContainer(rows->GetData(index, layout), *next);
                    else rows->RemoveAt(index, layout);
                }
                else if (next)
                {
                    if (rows->Num() == std::numeric_limits<int>::max()) return false;
                    rows->FindOrAdd(&name, layout, hash(), equals(), [&](void* new_key, void* new_value) {
                        key->InitializeValue(new_key);
                        value->InitializeValue(new_value);
                        key->SetPropertyValue(new_key, name);
                        value->SetPropertyValue(new_value, *next);
                    });
                }
                return read(name) == next;
            }
        };

        // Capture only the two flags this projection owns and preserve a missing key on rollback.
        inline std::string_view write_flags(const Flags& flags, std::optional<int> old_cash, int cash,
                                             std::optional<int> debt = {})
        {
            const auto old_debt = debt ? flags.read(debt_name()) : std::nullopt;
            if (old_cash == cash && (!debt || old_debt == debt)) return {};
            try
            {
                if ((old_cash == cash || flags.write(cash_name(), cash)) &&
                    (!debt || old_debt == debt || flags.write(debt_name(), debt))) return {};
            }
            catch (const std::exception&) {}
            const auto restore = [&](const U::FName& name, std::optional<int> before, int projected) {
                const auto observed = flags.read(name);
                return observed == before || (observed == projected && flags.write(name, before));
            };
            try
            {
                const bool cash_restored = restore(cash_name(), old_cash, cash);
                const bool debt_restored = !debt || restore(debt_name(), old_debt, *debt);
                if (cash_restored && debt_restored) return "wallet_write_rolled_back";
            }
            catch (const std::exception&) {}
            return "mutation_unverified_resident_wallet";
        }
    }

    // Each game process owns this on its game thread. The bridge authenticates the current
    // session and supplies the verified canonical or private stock save.
    class Wallet
    {
        struct Guest
        {
            U::FWeakObjectPtr save;
            detail::Token session, scope, stream;
            Counters local, acknowledged;
            int balance{};
            std::optional<int> debt;

            bool observe(int current)
            {
                if (balance == current) return true;
                const auto next = local.total + static_cast<std::int64_t>(current) - balance;
                if (local.sequence >= max_counter || next < -max_counter || next > max_counter) return false;
                local = {local.sequence + 1, next};
                balance = current;
                return true;
            }
        } guest;

        struct Report
        {
            detail::Token character, stream;
            Counters accepted;
        };
        detail::Token ledger_session;
        std::array<Report, 256> reports{};
        std::size_t report_count{};

    public:
        static std::optional<Balances> read_balances(U::UObject* save)
        {
            detail::Flags flags;
            if (!flags.bind(save)) return {};
            return Balances{flags.read(detail::cash_name()).value_or(0), flags.read(detail::debt_name()).value_or(0)};
        }

        bool tracks_guest(U::UObject* save, std::string_view session, std::string_view scope) const
        {
            return U::IsInGameThreadRaw() && save && guest.save.Get() == save &&
                guest.session.view() == session && guest.scope.view() == scope;
        }

        std::optional<GuestStatus> observe_guest(U::UObject* save, std::string_view session, std::string_view scope)
        {
            if (!detail::token(session) || !detail::token(scope)) return {};
            detail::Flags flags;
            if (!flags.bind(save)) return {};
            const auto cash = flags.read(detail::cash_name());
            const bool tracked = tracks_guest(save, session, scope);
            if (!cash && !tracked) return {};
            GuestStatus result{cash.value_or(0), {}};
            if (tracked)
            {
                if (!guest.observe(result.cash)) return {};
                // Debt is shared campaign state. A local stock action can change
                // the guest flag without causing the host's wallet frame to change.
                if (guest.debt && flags.read(detail::debt_name()) != guest.debt)
                    (void)detail::write_flags(flags, cash, result.cash, guest.debt);
                if (guest.local.sequence > guest.acknowledged.sequence)
                    result.pending = GuestChange{guest.session.view(), guest.stream.view(), guest.local.sequence, guest.local.total};
            }
            return result;
        }

        std::string_view sync_guest(U::UObject* save, std::string_view session, std::string_view scope,
            std::string_view stream, int cash, Counters acknowledged, std::optional<int> debt = {})
        {
            if (!detail::token(session) || !detail::token(scope) || !detail::token(stream) ||
                !detail::valid(acknowledged, 0)) return "wallet_guest_frame_invalid";
            detail::Flags flags;
            if (!flags.bind(save)) return detail::schema_unavailable;
            const auto current = flags.read(detail::cash_name());
            const bool same_stream = guest.session.view() == session && guest.scope.view() == scope && guest.stream.view() == stream;
            if (same_stream && guest.save.Get() == save && !guest.observe(current.value_or(0))) return "wallet_guest_counter_limit";
            const auto local = same_stream ? guest.local : Counters{};
            const auto prior = same_stream ? guest.acknowledged : Counters{};
            if (acknowledged.sequence < prior.sequence || acknowledged.sequence > local.sequence ||
                (acknowledged.sequence == prior.sequence && acknowledged.total != prior.total) ||
                (acknowledged.sequence == local.sequence && acknowledged.total != local.total))
                return "wallet_guest_acknowledgement_mismatch";

            const auto projected = detail::clamp_cash(static_cast<std::int64_t>(cash) + local.total - acknowledged.total);
            if (const auto error = detail::write_flags(flags, current, projected, debt); !error.empty()) return error;
            guest.save = save;
            guest.session.assign(session);
            guest.scope.assign(scope);
            guest.stream.assign(stream);
            guest.local = local;
            guest.acknowledged = acknowledged;
            guest.balance = projected;
            if (debt || !same_stream) guest.debt = debt;
            return {};
        }

        HostReportResult apply_host_report(U::UObject* save, std::string_view session, std::string_view character,
            std::string_view stream, Counters report)
        {
            if (!detail::token(session) || !detail::token(character) || !detail::token(stream) || !detail::valid(report, 1))
                return {"wallet_guest_report_invalid", {}, 0};
            detail::Flags flags;
            if (!flags.bind(save)) return {detail::schema_unavailable, {}, 0};
            if (ledger_session.view() != session)
            {
                ledger_session.assign(session);
                report_count = 0;
            }
            auto* entry = std::find_if(reports.data(), reports.data() + report_count, [&](const Report& prior) {
                return prior.character.view() == character && prior.stream.view() == stream;
            });
            const bool known = entry != reports.data() + report_count;
            const auto current = flags.read(detail::cash_name());
            const int before = current.value_or(0);
            if (known && report.sequence <= entry->accepted.sequence)
            {
                if (report.sequence == entry->accepted.sequence && report.total != entry->accepted.total)
                    return {"wallet_guest_report_conflict", {}, before};
                return {{}, entry->accepted, before};
            }
            if (!known && report_count == reports.size()) return {"wallet_guest_report_capacity", {}, before};
            const auto previous = known ? entry->accepted.total : 0;
            const int after = detail::clamp_cash(static_cast<std::int64_t>(before) + report.total - previous);
            if (after != before)
            {
                if (const auto error = detail::write_flags(flags, current, after); !error.empty()) return {error, {}, before};
            }
            if (!known)
            {
                entry->character.assign(character);
                entry->stream.assign(stream);
                ++report_count;
            }
            entry->accepted = report;
            return {{}, report, after};
        }

        void reset()
        {
            if (!U::IsInGameThreadRaw()) return;
            guest = {};
            ledger_session = {};
            report_count = 0;
        }
    };
}
