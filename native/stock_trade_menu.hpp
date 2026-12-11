#pragma once

#include "session_observation.hpp"
#include "weather_reflection.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <string_view>
#include <vector>
#include <Unreal/FWeakObjectPtr.hpp>
#include <Unreal/World.hpp>

namespace silverfish::stock_trade_menu
{
    namespace reflect = weather_reflection;
    namespace U = RC::Unreal;

    inline constexpr auto shop_screen = STR("/Game/Classes/GUI/New/ShopScreen.ShopScreen_C");
    inline constexpr auto barter_screen = STR("/Game/Classes/GUI/New/BarterScreen.BarterScreen_C");
    inline constexpr auto busy_message = STR("This trader is busy with another player.");

    [[nodiscard]] inline bool occupied(U::UObject* controller, U::UObject* stock,
        const U::TCHAR* screen_class, const U::TCHAR* owner_field)
    {
        if (!reflect::live(controller) || !reflect::live(stock)) return true;
        auto* menus = reflect::member<U::FArrayProperty>(controller, STR("MenuStack"));
        auto* entry = menus ? U::CastField<U::FObjectProperty>(menus->GetInner()) : nullptr;
        if (!entry) return true;
        U::FScriptArrayHelper stack(menus, menus->ContainerPtrToValuePtr<void>(controller));
        if (stack.Num() < 0 || stack.Num() > 16) return true;

        // If the stock widget class is unloaded, no instance of it is in the stack.
        auto* screen = reflect::find<U::UClass>(screen_class);
        if (!screen) return false;
        for (int index = 0; index < stack.Num(); ++index)
        {
            auto* menu = entry->GetObjectPropertyValue(stack.GetRawPtr(index));
            if (reflect::live(menu) && menu->GetClassPrivate()->IsChildOf(screen) &&
                reflect::object_field(menu, owner_field) == stock)
                return true;
        }
        return false;
    }

    enum class Kind { shop, barter };
    using Clock = std::chrono::steady_clock;
    inline constexpr auto lifetime = std::chrono::seconds{12};
    inline constexpr auto max_sequence = (std::uint64_t{1} << 53) - 1;
    inline constexpr std::string_view presence_action = "native-trade-screen-presence";

    struct SeatWindow
    {
        U::FWeakObjectPtr guest, connection, save, stock;
        Kind kind{};
        std::uint64_t sequence{};
        Clock::time_point expires{};
    };

    struct ListenWorld
    {
        U::FWeakObjectPtr world, driver, controller, save;
        std::vector<SeatWindow> windows;
    };

    inline thread_local ListenWorld listening;

    inline U::UObject* attached_connection(U::UObject* guest, U::UObject* driver)
    {
        if (!guest || !driver) return nullptr;
        auto* controller = reflect::object_field(guest, STR("Controller"));
        auto* connection = reflect::object_field(controller, STR("Player"));
        return connection && reflect::object_field(controller, STR("Pawn")) == guest &&
            reflect::object_field(connection, STR("Driver")) == driver &&
            reflect::object_field(connection, STR("PlayerController")) == controller ? connection : nullptr;
    }

    inline bool same_seat(const SeatWindow& window, U::UObject* guest, U::UObject* driver)
    {
        auto* connection = window.connection.Get();
        auto* save = window.save.Get();
        return connection && save && connection == attached_connection(guest, driver) &&
            save == reflect::object_field(guest, STR("Save"));
    }

    inline void refresh(const session_observation::Snapshot& host)
    {
        auto* save = host.pawns.empty() ? nullptr : host.pawns.front().save;
        if (listening.world.Get() != host.world || listening.driver.Get() != host.driver ||
            listening.controller.Get() != host.controller || listening.save.Get() != save)
            listening = {host.world, host.driver, host.controller, save, {}};
        std::erase_if(listening.windows, [&](const auto& entry) {
            auto* guest = entry.guest.Get();
            if (host.pawns.empty() || !same_seat(entry, guest, host.driver)) return true;
            return std::none_of(host.pawns.begin() + 1, host.pawns.end(),
                [guest](const auto& seat) { return seat.actor == guest; });
        });
    }

    inline SeatWindow* seat_window(U::UObject* guest, Kind kind)
    {
        auto found = std::ranges::find_if(listening.windows, [guest, kind](const auto& window) {
            return window.guest.Get() == guest && window.kind == kind;
        });
        return found == listening.windows.end() ? nullptr : &*found;
    }

    inline bool reserved_for_other(U::UObject* stock, U::UObject* guest)
    {
        const auto now = Clock::now();
        return std::ranges::any_of(listening.windows, [stock, guest, now](const auto& window) {
            auto* owner = window.guest.Get();
            if (!owner || owner == guest || window.stock.Get() != stock || now >= window.expires) return false;
            auto* driver = listening.driver.Get();
            if (!same_seat(window, owner, driver)) return false;
            auto* connection = window.connection.Get();

            // The pawn and its controller can outlive removal from the driver.
            // A host opening the menu may arrive before the next guest refresh.
            auto* array = reflect::member<U::FArrayProperty>(driver, STR("ClientConnections"));
            auto* entry = array ? U::CastField<U::FObjectProperty>(array->GetInner()) : nullptr;
            if (!entry) return false;
            U::FScriptArrayHelper clients(array, array->ContainerPtrToValuePtr<void>(driver));
            const int count = clients.Num();
            if (count < 1 || count > static_cast<int>(session_observation::host_roster_limit)) return false;
            int matches{};
            for (int index = 0; index < count; ++index)
                if (entry->GetObjectPropertyValue(clients.GetRawPtr(index)) == connection) ++matches;
            return matches == 1;
        });
    }

    inline bool occupied_by_other(const session_observation::Snapshot& host, U::UObject* guest,
        U::UObject* stock, Kind kind)
    {
        const auto cash = kind == Kind::shop;
        return occupied(host.controller, stock, cash ? shop_screen : barter_screen, cash ? STR("Shop") : STR("Trader")) ||
            reserved_for_other(stock, guest);
    }

    inline bool available(const session_observation::Snapshot& host, U::UObject* guest,
        U::UObject* stock, Kind kind, std::uint64_t sequence, bool catalog)
    {
        refresh(host);
        if (occupied_by_other(host, guest, stock, kind)) return false;
        if (!sequence) return true;
        if (!attached_connection(guest, host.driver) || !reflect::live(reflect::object_field(guest, STR("Save"))))
            return false;
        auto* slot = seat_window(guest, kind);
        if (slot && slot->sequence == sequence && slot->stock.Get() == stock)
        {
            // Timeout frees the trader. A matching still-open screen can reclaim
            // it, while an explicit close clears the target and keeps the serial.
            slot->expires = Clock::now() + lifetime;
            return true;
        }
        if (!catalog) return false;
        return slot ? slot->sequence < sequence : listening.windows.size() < 2 * session_observation::host_roster_limit;
    }

    inline void reserve(U::UObject* guest, U::UObject* stock, Kind kind, std::uint64_t sequence)
    {
        if (!sequence) return;
        auto* connection = attached_connection(guest, listening.driver.Get());
        auto* save = reflect::object_field(guest, STR("Save"));
        if (!connection || !reflect::live(save)) return;
        const SeatWindow window{guest, connection, save, stock, kind, sequence, Clock::now() + lifetime};
        if (auto* slot = seat_window(guest, kind)) *slot = window;
        else if (listening.windows.size() < 2 * session_observation::host_roster_limit)
            listening.windows.push_back(window);
    }

    inline void release_seat(const session_observation::Snapshot& host, U::UObject* guest)
    {
        refresh(host);
        for (auto& window : listening.windows)
            if (window.guest.Get() == guest) window.expires = {};
    }

    inline bool presence(const session_observation::Snapshot& host, U::UObject* guest,
        Kind kind, std::uint64_t sequence, bool closing)
    {
        refresh(host);
        auto* slot = seat_window(guest, kind);
        if (slot && slot->sequence == sequence)
        {
            if (closing)
            {
                slot->stock.Reset();
                return true;
            }
            auto* stock = slot->stock.Get();
            if (!reflect::live(stock) || stock->GetWorld() != host.world ||
                (Clock::now() >= slot->expires && occupied_by_other(host, guest, stock, kind))) return false;
            slot->expires = Clock::now() + lifetime;
            return true;
        }
        if (closing && (!slot || slot->sequence < sequence))
        {
            // A close can arrive before its catalogue request. Remember the
            // closed screen so that late request cannot reopen its reservation.
            auto* connection = attached_connection(guest, host.driver);
            auto* save = reflect::object_field(guest, STR("Save"));
            if (!connection || !reflect::live(save)) return false;
            const SeatWindow closed{guest, connection, save, nullptr, kind, sequence, {}};
            if (slot) *slot = closed;
            else if (listening.windows.size() < 2 * session_observation::host_roster_limit)
                listening.windows.push_back(closed);
        }
        return closing;
    }

    inline U::UObject* blocked_host_pawn(U::UObject* controller, U::UObject* menu)
    {
        if (!reflect::live(controller) || controller != listening.controller.Get() ||
            controller->GetWorld() != listening.world.Get() || !listening.driver.Get() || !listening.save.Get() ||
            reflect::object_field(listening.world.Get(), STR("NetDriver")) != listening.driver.Get() ||
            !reflect::live(menu)) return nullptr;
        auto* kind = menu->GetClassPrivate();
        auto* shop = reflect::find<U::UClass>(shop_screen);
        auto* barter = reflect::find<U::UClass>(barter_screen);
        const auto* field = shop && kind->IsChildOf(shop) ? STR("Shop") :
            barter && kind->IsChildOf(barter) ? STR("Trader") : nullptr;
        auto* stock = field ? reflect::object_field(menu, field) : nullptr;
        if (!reflect::live(stock) || stock->GetWorld() != listening.world.Get() || !reserved_for_other(stock, nullptr))
            return nullptr;
        return reflect::object_field(controller, STR("Pawn"));
    }
}
