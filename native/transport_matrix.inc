namespace
{
    namespace matrix_native = silverfish::native_transport;
    namespace matrix_reflection = silverfish::weather_reflection;
    constexpr int matrix_cost = 100;
    constexpr std::size_t matrix_payload_limit = 256 * 1024;

    struct MatrixCanister
    {
        int ammo, value;
        bool operator==(const MatrixCanister&) const = default;
    };

    struct MatrixEather
    {
        double remainder{};
        std::map<Guid, MatrixCanister> canisters;
        bool operator==(const MatrixEather&) const = default;
    };

    struct MatrixCharge
    {
        Unreal::FWeakObjectPtr world, save;
        std::string campaign;
        Guid matrix, trip;
        MatrixEather before;
        int charged{};
        matrix_native::MatrixResult result{false, "mutation_unverified_matrix_eather_charge"};
    };

    thread_local std::deque<MatrixCharge> matrix_charges;

    struct MatrixPlacement
    {
        Unreal::FWeakObjectPtr world, save;
        std::string campaign, destination;
        Guid matrix, trip;
        std::array<double, 3> position, rotation;
        std::optional<MatrixEather> paid;
        matrix_native::MatrixResult placed;
    };

    thread_local std::optional<MatrixPlacement> matrix_placement;

    bool matrix_carry_valid(double carry)
    {
        return std::isfinite(carry) && carry >= 0. && carry < 1.;
    }

    auto* matrix_carry_field(Unreal::UObject* instance)
    {
        return exact_class(instance, instance_path) ? field<Unreal::FDoubleProperty>(instance, STR("EatherRemainder")) : nullptr;
    }

    bool matrix_owner(Unreal::UObject* instance, Unreal::UObject* save)
    {
        return scope.host && active_scope() && live(instance) && scope.instance.Get() == instance &&
            object_field(instance, STR("As Player FP")) == scope.pawn.Get() && canonical_host_save() == save;
    }

    struct MatrixSnapshot
    {
        MatrixEather eather;
        int total{}, rows{};
    };

    std::optional<MatrixSnapshot> matrix_snapshot(Unreal::UObject* instance, Unreal::UObject* save, const MatrixInventory& inventory)
    {
        auto* carry = matrix_carry_field(instance);
        auto* item_class = field<Unreal::FClassProperty>(inventory.row_type, item_class_name);
        auto* ammo = field<Unreal::FIntProperty>(inventory.row_type, item_ammo_name);
        auto* value = field<Unreal::FIntProperty>(inventory.row_type, item_value_name);
        const GuidFields guid(inventory.row_type);
        auto* item_base = matrix_reflection::find<Unreal::UClass>(STR("/Game/Classes/Items/Item_Master_BP.Item_Master_BP_C"));
        if (!carry || !item_class || !ammo || !value || !guid.valid() || !item_base || !matrix_owner(instance, save))
            return {};
        Unreal::FScriptArrayHelper backpack(inventory.backpack, inventory.backpack->ContainerPtrToValuePtr<void>(save));
        MatrixSnapshot snapshot;
        snapshot.rows = backpack.Num();
        snapshot.eather.remainder = carry->GetPropertyValueInContainer(instance);
        if (snapshot.rows < 0 || snapshot.rows > inventory_limit || !matrix_carry_valid(snapshot.eather.remainder)) return {};
        for (int index = 0; index < snapshot.rows; ++index)
        {
            auto* row = backpack.GetRawPtr(index);
            auto* type = Unreal::Cast<Unreal::UClass>(object_value(item_class, row));
            auto* defaults = live(type) && type->IsChildOf(item_base) ? type->GetClassDefaultObject().Get() : nullptr;
            auto* category = field<Unreal::FByteProperty>(defaults, STR("ItemType"));
            if (!category || !matrix_reflection::valid(defaults)) return {};
            if (category->GetPropertyValueInContainer(defaults) != 10) continue;
            const auto id = guid.read(row);
            const auto units = ammo->GetPropertyValueInContainer(row);
            if (id == Guid{} || units < 0 || units > std::numeric_limits<int>::max() - snapshot.total ||
                !snapshot.eather.canisters.emplace(id, MatrixCanister{units, value->GetPropertyValueInContainer(row)}).second)
                return {};
            snapshot.total += units;
        }
        return snapshot;
    }

    template<typename T>
    T* matrix_parameter(Unreal::UFunction* function, const Unreal::TCHAR* name, int offset, bool out = false)
    {
        auto* property = field<T>(function, name);
        if (!property || property->GetOffset_Internal() != offset || !property->HasAnyPropertyFlags(Unreal::CPF_Parm) ||
            property->HasAnyPropertyFlags(Unreal::CPF_OutParm) != out ||
            property->HasAnyPropertyFlags(Unreal::CPF_ReturnParm)) return nullptr;
        return property;
    }

    bool matrix_script(Unreal::UFunction* function, Unreal::UClass* owner, unsigned count, unsigned size, bool library = false)
    {
        return live(function) && owner && function->GetOuterPrivate() == owner && !function->GetReturnProperty() &&
            function->GetNumParms() == count && function->GetParmsSize() == size &&
            !function->HasAnyFunctionFlags(Unreal::FUNC_Native | Unreal::FUNC_Net) &&
            function->HasAnyFunctionFlags(Unreal::FUNC_Static) == library;
    }

    std::optional<int> matrix_affinity(Unreal::UObject* instance)
    {
        static const Unreal::FName effect{STR("EatherAffinity")};
        auto* function = instance->GetFunctionByNameInChain(Unreal::FName{STR("FindPassiveEffect"), Unreal::FNAME_Find});
        auto* name = matrix_parameter<Unreal::FNameProperty>(function, STR("EffectName"), 0);
        auto* count = matrix_parameter<Unreal::FBoolProperty>(function, STR("CountInstances"), 8);
        auto* active = matrix_parameter<Unreal::FBoolProperty>(function, STR("EffectActive"), 9, true);
        auto* instances = matrix_parameter<Unreal::FIntProperty>(function, STR("Instances"), 12, true);
        alignas(std::max_align_t) std::array<std::byte, 16> args{};
        if (!matrix_script(function, instance->GetClassPrivate(), 4, args.size()) ||
            !name || !count || !active || !instances) return {};
        name->SetPropertyValueInContainer(args.data(), effect);
        count->SetPropertyValueInContainer(args.data(), true);
        instance->ProcessEvent(function, args.data());
        const auto actual = instances->GetPropertyValueInContainer(args.data());
        return actual >= 0 && active->GetPropertyValueInContainer(args.data()) == (actual > 0)
            ? std::optional{actual} : std::nullopt;
    }

    std::optional<int> matrix_available(Unreal::UObject* instance, Unreal::UObject* pawn, bool adjusted)
    {
        auto* owner = matrix_reflection::find<Unreal::UClass>(
            STR("/Game/Classes/Libraries/Fuctions_Lib/FL_Items.FL_Items_C"));
        auto* defaults = owner ? owner->GetClassDefaultObject().Get() : nullptr;
        auto* function = matrix_reflection::find<Unreal::UFunction>(
            STR("/Game/Classes/Libraries/Fuctions_Lib/FL_Items.FL_Items_C:FindEather_InBackPack"));
        auto* game = matrix_parameter<Unreal::FObjectProperty>(function, STR("GameInstance"), 0);
        auto* use = matrix_parameter<Unreal::FBoolProperty>(function, STR("UseAffinity"), 8);
        auto* context = matrix_parameter<Unreal::FObjectProperty>(function, STR("__WorldContext"), 16);
        auto* count = matrix_parameter<Unreal::FIntProperty>(function, STR("EatherFound"), 24, true);
        alignas(std::max_align_t) std::array<std::byte, 28> args{};
        if (!matrix_reflection::valid(defaults) || defaults->GetClassPrivate() != owner ||
            !defaults->HasAnyFlags(Unreal::RF_ClassDefaultObject) ||
            !matrix_script(function, owner, 4, args.size(), true) || !game || !use || !context || !count ||
            game->GetPropertyClass().Get() != instance->GetClassPrivate() ||
            context->GetPropertyClass().Get() != matrix_reflection::find<Unreal::UClass>(STR("/Script/CoreUObject.Object")))
            return {};
        game->SetObjectPropertyValue(game->ContainerPtrToValuePtr<void>(args.data()), instance);
        use->SetPropertyValueInContainer(args.data(), adjusted);
        context->SetObjectPropertyValue(context->ContainerPtrToValuePtr<void>(args.data()), pawn);
        defaults->ProcessEvent(function, args.data());
        return count->GetPropertyValueInContainer(args.data());
    }

    struct MatrixQuote
    {
        int charged, available, affinity;
        double remainder;
    };

    auto matrix_quote(Unreal::UObject* instance, Unreal::UObject* save,
        const MatrixSnapshot& stock, MatrixQuote& quote) -> std::string_view
    {
        const auto affinity = matrix_affinity(instance);
        if (!affinity || !matrix_owner(instance, save)) return "matrix_eather_affinity_unavailable";
        const double factor = std::pow(.75, *affinity);
        if (!(factor > 0. && factor <= 1.)) return "matrix_eather_affinity_out_of_range";
        const auto raw = matrix_available(instance, scope.pawn.Get(), false);
        if (!raw || !matrix_owner(instance, save)) return "matrix_eather_availability_mismatch";
        const auto adjusted = matrix_available(instance, scope.pawn.Get(), true);
        const double ratio = stock.rows == 0 ? 0. : (stock.total + stock.eather.remainder) / factor;
        if (!adjusted || !matrix_owner(instance, save) || *raw != stock.total ||
            ratio < 0. || ratio >= static_cast<double>(std::numeric_limits<int>::max()) + 1. ||
            *adjusted != static_cast<int>(std::floor(ratio)))
            return "matrix_eather_availability_mismatch";
        const double cost = matrix_cost * factor - stock.eather.remainder;
        const double charged = std::ceil(cost);
        if (*adjusted < matrix_cost || charged > stock.total) return "matrix_eather_insufficient";
        if (charged < 0. || charged > matrix_cost || !matrix_carry_valid(charged - cost))
            return "matrix_eather_stock_cost_invalid";
        quote = {static_cast<int>(charged), *adjusted, *affinity, charged - cost};
        return {};
    }

    template<typename T>
    std::optional<T> matrix_number(std::string_view text)
    {
        if (text.empty()) return {};
        T value{};
        const auto end = text.data() + text.size();
        const auto read = std::from_chars(text.data(), end, value);
        return read.ec == std::errc{} && read.ptr == end ? std::optional{value} : std::nullopt;
    }

    std::optional<std::array<double, 6>> matrix_pose(std::string_view payload)
    {
        if (payload.empty() || payload.size() > 160 || !payload.ends_with('\n')) return {};
        payload.remove_suffix(1);
        std::array<double, 6> axes{};
        for (std::size_t index{}; index < axes.size(); ++index)
        {
            const auto end = payload.find('\t');
            if ((end != payload.npos) != (index + 1 < axes.size())) return {};
            const auto value = matrix_number<double>(payload.substr(0, end));
            if (!value || !std::isfinite(*value) || std::abs(*value) > (index < 3 ? 1.e8 : 360.)) return {};
            axes[index] = *value;
            if (end != payload.npos) payload.remove_prefix(end + 1);
        }
        return axes;
    }

    std::string matrix_pose_rows(const std::array<double, 3>& position, const std::array<double, 3>& rotation)
    {
        return std::format("native-matrix-anchor\t{:.17g}\t{:.17g}\t{:.17g}\t{:.17g}\t{:.17g}\t{:.17g}\n",
            position[0], position[1], position[2], rotation[0], rotation[1], rotation[2]);
    }

    bool matrix_place_scope(Unreal::UObject* save, std::string_view campaign, const Guid& guid, const Guid& trip)
    {
        return matrix_placement && matrix_placement->world.Get() == scope.world.Get() &&
            matrix_placement->save.Get() == save && matrix_placement->campaign == campaign &&
            matrix_placement->matrix == guid && matrix_placement->trip == trip;
    }

    matrix_native::MatrixResult check_matrix_pose(const silverfish::session_observation::HostRoster& roster,
        Unreal::UObject* save, std::string_view campaign, const Guid& guid, const Guid& trip, std::string_view payload)
    {
        const auto boundary = payload.find('\n');
        if (boundary == payload.npos || boundary > 300) return {false, "matrix_destination_invalid"};
        const auto destination = payload.substr(0, boundary);
        if (!silverfish::native_zone::cooked_campaign_world(destination)) return {false, "matrix_destination_invalid"};
        const auto axes = matrix_pose(payload.substr(boundary + 1));
        if (!axes) return {false, "matrix_anchor_transform_invalid"};
        const std::array position{(*axes)[0], (*axes)[1], (*axes)[2]};
        const std::array rotation{(*axes)[3], (*axes)[4], (*axes)[5]};
        if (matrix_place_scope(save, campaign, guid, trip))
        {
            if (matrix_placement->destination != destination || matrix_placement->position != position ||
                matrix_placement->rotation != rotation)
                return {false, "matrix_trip_pose_conflict"};
            if (matrix_placement->placed.accepted)
                return {true, "place_ready", matrix_pose_rows(position, rotation)};
        }
        std::string_view reason;
        if (!silverfish::native_host_travel::warp_matrix_party(roster, position, rotation, true, reason))
            return {false, reason};
        if (!matrix_place_scope(save, campaign, guid, trip))
            matrix_placement.emplace(MatrixPlacement{scope.world.Get(), save, std::string{campaign},
                std::string{destination}, guid, trip, position, rotation});
        return {true, "place_ready", matrix_pose_rows(position, rotation)};
    }

    struct MatrixExpected
    {
        MatrixEather eather;
        int charge{-1};
    };

    std::optional<MatrixExpected> matrix_expected(std::string_view payload, bool charging)
    {
        if (payload.empty() || payload.size() > matrix_payload_limit || !payload.ends_with('\n')) return {};
        const auto first = payload.find('\n');
        const auto header = payload.substr(0, first);
        const auto split = header.find('\t');
        const auto carry = matrix_number<double>(header.substr(0, split));
        if (!carry || !matrix_carry_valid(*carry) || (split != header.npos) != charging) return {};
        MatrixExpected result{{*carry}};
        if (charging)
        {
            const auto charge = matrix_number<int>(header.substr(split + 1));
            if (!charge || *charge < 0 || *charge > matrix_cost) return {};
            result.charge = *charge;
        }
        payload.remove_prefix(first + 1);
        while (!payload.empty())
        {
            const auto end = payload.find('\n');
            const auto row = payload.substr(0, end);
            payload.remove_prefix(end + 1);
            const auto one = row.find('\t');
            if (one != 32 || result.eather.canisters.size() >= inventory_limit) return {};
            const auto two = row.find('\t', one + 1);
            if (two == row.npos) return {};
            Guid guid{};
            const auto ammo = matrix_number<int>(row.substr(one + 1, two - one - 1));
            const auto value = matrix_number<int>(row.substr(two + 1));
            if (!parse_guid(row.substr(0, one), guid) || !ammo || *ammo < 0 || !value ||
                !result.eather.canisters.emplace(guid, MatrixCanister{*ammo, *value}).second)
                return {};
        }
        return result;
    }

    void append_matrix_snapshot(std::string& rows, std::string_view phase, const MatrixEather& stock)
    {
        rows += std::format("native-matrix-eather\t{}\t{:.17g}\n", phase, stock.remainder);
        for (const auto& [guid, item] : stock.canisters)
        {
            const auto name = format_guid(guid);
            rows += std::format("native-matrix-canister\t{}\t{}\t{}\t{}\n", phase,
                std::string_view{name.data(), name.size()}, item.ammo, item.value);
        }
    }

    bool verify_matrix_charge(const MatrixEather& before, const MatrixEather& after, const MatrixQuote& quote)
    {
        if (before.canisters.size() != after.canisters.size() || std::abs(after.remainder - quote.remainder) > 1.e-12)
            return false;
        int charged = 0;
        for (const auto& [guid, old] : before.canisters)
        {
            const auto item = after.canisters.find(guid);
            if (item == after.canisters.end() || item->second.ammo > old.ammo) return false;
            charged += old.ammo - item->second.ammo;
        }
        return charged == quote.charged;
    }

    matrix_native::MatrixResult charge_matrix(Unreal::UObject* instance, Unreal::UObject* save,
        const MatrixInventory& inventory, const MatrixSnapshot& stock, const MatrixExpected& expected,
        std::string_view campaign, const Guid& guid, const Guid& trip)
    {
        std::erase_if(matrix_charges, [&](const auto& prior) {
            return prior.world.Get() != scope.world.Get() || prior.save.Get() != save || prior.campaign != campaign;
        });
        if (const auto prior = std::ranges::find(matrix_charges, trip, &MatrixCharge::trip); prior != matrix_charges.end())
        {
            if (prior->matrix != guid || prior->before != expected.eather || prior->charged != expected.charge)
                return {false, "matrix_trip_receipt_conflict"};
            return prior->result;
        }
        if (stock.eather != expected.eather) return {false, "matrix_eather_before_mismatch"};
        MatrixQuote quote{};
        if (const auto error = matrix_quote(instance, save, stock, quote); !error.empty()) return {false, error};
        if (quote.charged != expected.charge) return {false, "matrix_eather_quote_changed"};
        auto* spend = instance->GetFunctionByNameInChain(Unreal::FName{STR("SpendEather"), Unreal::FNAME_Find});
        auto* amount = matrix_parameter<Unreal::FIntProperty>(spend, STR("SpendAmmount"), 0);
        if (!matrix_script(spend, instance->GetClassPrivate(), 1, sizeof(int)) || !amount)
            return {false, "matrix_eather_spend_schema_unavailable"};
        const auto current = matrix_snapshot(instance, save, inventory);
        if (!current || current->eather != stock.eather) return {false, "matrix_eather_before_mismatch"};
        if (matrix_charges.size() == 4)
        {
            if (!matrix_charges.front().result.accepted) return {false, "matrix_eather_receipt_capacity"};
            matrix_charges.pop_front();
        }

        auto& receipt = matrix_charges.emplace_back(MatrixCharge{scope.world.Get(), save, std::string{campaign},
            guid, trip, expected.eather, quote.charged});
        alignas(std::max_align_t) std::array<std::byte, sizeof(int)> args{};
        amount->SetPropertyValueInContainer(args.data(), matrix_cost);
        instance->ProcessEvent(spend, args.data());
        const auto after = matrix_snapshot(instance, save, inventory);
        if (!after || !verify_matrix_charge(stock.eather, after->eather, quote)) return receipt.result;
        matrix_placement->paid = after->eather;
        std::string rows = std::format("native-matrix-charge\t{}\t{}\n", matrix_cost, quote.charged);
        append_matrix_snapshot(rows, "before", stock.eather);
        append_matrix_snapshot(rows, "after", after->eather);
        receipt.result = {true, "charged", std::move(rows)};
        return receipt.result;
    }
}

silverfish::native_transport::MatrixResult silverfish::native_transport::operate_resident_matrix(
    const session_observation::Snapshot& snapshot, const session_observation::HostRoster& roster,
    Unreal::UObject* save, std::string_view host_scope,
    std::string_view operation, std::string_view guid_text, std::string_view trip_text, std::string_view payload)
{
    if (host_scope.empty() || !configure_resident_transport(snapshot, save, host_scope))
        return {false, "current_matrix_host_required"};
    auto* instance = scope.instance.Get();
    if (!matrix_owner(instance, save)) return {false, "current_matrix_host_required"};
    Guid guid{}, trip{};
    const bool charging = operation == "charge", restoring = operation == "restore-remainder";
    const bool check_pose = operation == "place-check", placing = operation == "place";
    if (!parse_guid(guid_text, guid) || ((charging || restoring || check_pose || placing) ? !parse_guid(trip_text, trip) : trip_text != "-") ||
        (!charging && !restoring && !check_pose && !payload.empty()))
        return {false, "matrix_request_invalid"};

    MatrixInventory inventory;
    if (const auto error = locate_matrix(save, guid, inventory); !error.empty()) return {false, error};
    if (!inventory.row) return {false, "owned_matrix_guid_required"};
    if (operation == "record")
    {
        auto* pawn = snapshot.pawns.front().actor;
        const auto location = pawn->K2_GetActorLocation();
        const auto rotation = pawn->K2_GetActorRotation();
        std::array axes{location.X(), location.Y(), location.Z(), rotation.GetPitch(), rotation.GetYaw(), rotation.GetRoll()};
        for (std::size_t index = 0; index < axes.size(); ++index)
            if (!std::isfinite(axes[index]) || std::abs(axes[index]) > (index < 3 ? 1.e8 : 360.))
                return {false, "matrix_anchor_transform_invalid"};
        if (!matrix_owner(instance, save)) return {false, "matrix_anchor_scope_changed"};
        return {true, "recorded", matrix_pose_rows({axes[0], axes[1], axes[2]}, {axes[3], axes[4], axes[5]})};
    }
    if (check_pose) return check_matrix_pose(roster, save, host_scope, guid, trip, payload);

    const auto stock = matrix_snapshot(instance, save, inventory);
    if (!stock) return {false, "matrix_eather_stock_schema_unavailable"};
    std::string rows;
    if (operation == "inspect")
    {
        append_matrix_snapshot(rows, "current", stock->eather);
        return {true, "present", std::move(rows)};
    }
    if (operation == "qualify")
    {
        MatrixQuote quote{};
        if (const auto error = matrix_quote(instance, save, *stock, quote); !error.empty()) return {false, error};
        append_matrix_snapshot(rows, "before", stock->eather);
        rows += std::format("native-matrix-quote\t{}\t{}\t{}\t{}\t{:.17g}\n", matrix_cost,
            quote.charged, quote.available, quote.affinity, quote.remainder);
        return {true, "qualified", std::move(rows)};
    }
    if (!(charging || restoring || placing)) return {false, "matrix_request_invalid"};
    if (!matrix_place_scope(save, host_scope, guid, trip)) return {false, "matrix_trip_pose_required"};
    if (placing)
    {
        if (matrix_placement->destination != roster.map) return {false, "matrix_travel_destination_changed"};
        if (matrix_placement->placed.accepted || !matrix_placement->placed.status.empty()) return matrix_placement->placed;
        if (matrix_placement->paid != stock->eather) return {false, "matrix_paid_inventory_changed"};
        std::string_view reason;
        const auto arrival = silverfish::native_host_travel::warp_matrix_party(roster,
            matrix_placement->position, matrix_placement->rotation, false, reason);
        if (!arrival)
        {
            if (reason.starts_with("mutation_unverified_")) matrix_placement->placed = {false, reason};
            return {false, reason};
        }
        matrix_placement->placed = {true, "placed", matrix_pose_rows(arrival->position, matrix_placement->rotation)};
        return matrix_placement->placed;
    }
    const auto expected = matrix_expected(payload, charging);
    if (!expected) return {false, "matrix_expected_eather_invalid"};
    if (charging) return charge_matrix(instance, save, inventory, *stock, *expected, host_scope, guid, trip);
    if (stock->eather.canisters != expected->eather.canisters) return {false, "matrix_eather_before_mismatch"};
    if (stock->eather.remainder != expected->eather.remainder)
    {
        if (stock->eather.remainder != 0.) return {false, "matrix_eather_recovery_carry_conflict"};
        matrix_carry_field(instance)->SetPropertyValueInContainer(instance, expected->eather.remainder);
        const auto updated = matrix_snapshot(instance, save, inventory);
        if (!updated || updated->eather != expected->eather)
            return {false, "mutation_unverified_matrix_eather_restore"};
    }
    matrix_placement->paid = expected->eather;
    append_matrix_snapshot(rows, "current", expected->eather);
    return {true, "restored", std::move(rows)};
}

std::optional<silverfish::native_transport::MatrixPose> silverfish::native_transport::resident_matrix_departure(
    const session_observation::Snapshot& snapshot, Unreal::UObject* save, std::string_view campaign,
    std::string_view destination, std::string_view guid_text, std::string_view trip_text)
{
    Guid guid{}, trip{};
    if (!parse_guid(guid_text, guid) || !parse_guid(trip_text, trip) || !configure_resident_transport(snapshot, save, campaign) ||
        !matrix_place_scope(save, campaign, guid, trip) || matrix_placement->destination != destination ||
        destination == snapshot.map || !matrix_placement->paid)
        return {};
    MatrixInventory inventory;
    if (!locate_matrix(save, guid, inventory).empty() || !inventory.row) return {};
    const auto stock = matrix_snapshot(scope.instance.Get(), save, inventory);
    if (!stock || stock->eather != matrix_placement->paid) return {};
    return MatrixPose{matrix_placement->position, matrix_placement->rotation};
}
