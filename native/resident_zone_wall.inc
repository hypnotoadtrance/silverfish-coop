    namespace wall_engine = silverfish::weather_reflection;
    constexpr double wall_approach_distance = 480.0;
    constexpr double wall_notice_distance = 220.0;
    constexpr double wall_discovery_distance = 1800.0;
    constexpr double wall_rescan_distance_squared = (wall_discovery_distance / 2) * (wall_discovery_distance / 2);
    constexpr auto wall_box_class = STR("/Script/Engine.BoxComponent");
    constexpr auto wall_extent_path = STR("/Script/Engine.BoxComponent:GetScaledBoxExtent");
    constexpr auto wall_location_path = STR("/Script/Engine.SceneComponent:K2_GetComponentLocation");
    constexpr auto wall_rotation_path = STR("/Script/Engine.SceneComponent:K2_GetComponentRotation");
    constexpr auto wall_vector = STR("/Script/CoreUObject.Vector");
    constexpr auto wall_rotator = STR("/Script/CoreUObject.Rotator");
    constexpr auto projected_wall_lease = std::chrono::milliseconds{2500};
    constexpr std::size_t max_projected_walls = 12;
    constexpr double wall_coordinate_limit = 10000000.;
    constexpr double wall_precision = 100.;
    using WallRow = std::array<std::int32_t, 9>;

    struct ResidentWall
    {
        Unreal::FWeakObjectPtr source, box, blocker, ignored_capsule;
        Point center, extent, rotation;
        std::array<Point, 3> axes;

        double distance_to(const Point& at) const
        {
            const auto offset = at - center;
            const std::array limits{extent.x, extent.y, extent.z};
            double squared{};
            for (std::size_t i = 0; i < axes.size(); ++i)
            {
                const auto outside = std::max(0.0, std::abs(offset.dot(axes[i])) - limits[i]);
                squared += outside * outside;
            }
            return std::sqrt(squared);
        }
    };

    struct ResidentWalls
    {
        Unreal::FWeakObjectPtr world, pawn, popup;
        Clock::time_point scan_at{}, notice_at{};
        Point scan_position;
        std::vector<ResidentWall> walls;
        std::string runtime_rows, projected_visit;
        Clock::time_point projected_expiry{};
        std::vector<WallRow> projected_rows;
        std::vector<ResidentWall> projected_walls;
    };
    thread_local ResidentWalls resident_walls;

    std::optional<Point> wall_transform_part(Unreal::UObject* component, const Unreal::TCHAR* method,
                                             const Unreal::TCHAR* type = wall_vector)
    {
        static_assert(sizeof(Point) == 3 * sizeof(double));
        wall_engine::Call call{component, method, 1, sizeof(Point)};
        auto* field = call.param<Unreal::FStructProperty>(STR("ReturnValue"), 0, sizeof(Point), true);
        if (!field || field->GetStruct().Get() != wall_engine::find<Unreal::UScriptStruct>(type)) return {};
        call.invoke(component);
        Point out;
        std::memcpy(&out, call.data.data(), sizeof(out));
        return out.finite() ? std::optional{out} : std::nullopt;
    }

    bool ignore_exit_wall(Unreal::UObject* capsule, Unreal::UObject* blocker, bool ignore)
    {
        if (!live_object(capsule) || !live_object(blocker)) return false;
        wall_engine::Call call{capsule, STR("/Script/Engine.PrimitiveComponent:IgnoreActorWhenMoving"), 2, 9};
        if (!call.object(STR("Actor"), 0, STR("/Script/Engine.Actor")) ||
            !call.set_bool(STR("bShouldIgnore"), sizeof(void*), ignore)) return false;
        call.copy_at(0, blocker);
        call.invoke(capsule);
        return true;
    }

    void release_wall(ResidentWall& wall)
    {
        auto* actor = static_cast<Unreal::AActor*>(wall.blocker.Get());
        if (!live_actor_for_wall(actor)) return;
        ignore_exit_wall(wall.ignored_capsule.Get(), actor, false);
        actor->SetActorEnableCollision(false);
        actor->K2_DestroyActor();
    }

    void clear_resident_walls()
    {
        for (auto& wall : resident_walls.walls) release_wall(wall);
        for (auto& wall : resident_walls.projected_walls) release_wall(wall);
        silverfish::stock_alert::remove(resident_walls.popup.Get());
        resident_walls = {};
    }

    bool configure_wall_collision(Unreal::AActor* actor, Unreal::UObject* box, const Point& extent)
    {
        using Byte = Unreal::FByteProperty;
        wall_engine::Call resize{box, STR("/Script/Engine.BoxComponent:SetBoxExtent"), 2, 25};
        wall_engine::Call channel{box, STR("/Script/Engine.PrimitiveComponent:SetCollisionObjectType"), 1, 1};
        wall_engine::Call responses{box, STR("/Script/Engine.PrimitiveComponent:SetCollisionResponseToAllChannels"), 1, 1};
        wall_engine::Call pawn{box, STR("/Script/Engine.PrimitiveComponent:SetCollisionResponseToChannel"), 2, 2};
        wall_engine::Call overlaps{box, STR("/Script/Engine.PrimitiveComponent:SetGenerateOverlapEvents"), 1, 1};
        wall_engine::Call enable{box, STR("/Script/Engine.PrimitiveComponent:SetCollisionEnabled"), 1, 1};
        wall_engine::Call read_mode{box, STR("/Script/Engine.PrimitiveComponent:GetCollisionEnabled"), 1, 1};
        wall_engine::Call read_pawn{box, STR("/Script/Engine.PrimitiveComponent:GetCollisionResponseToChannel"), 2, 2};
        auto* mode = read_mode.param<Byte>(STR("ReturnValue"), 0, 1, true);
        auto* response = read_pawn.param<Byte>(STR("ReturnValue"), 1, 1, true);
        if (!resize.structure(STR("InBoxExtent"), 0, sizeof(Point), wall_vector) ||
            !resize.set_bool(STR("bUpdateOverlaps"), sizeof(Point), false) ||
            !channel.param<Byte>(STR("Channel"), 0, 1) || !responses.param<Byte>(STR("NewResponse"), 0, 1) ||
            !pawn.param<Byte>(STR("Channel"), 0, 1) || !pawn.param<Byte>(STR("NewResponse"), 1, 1) ||
            !overlaps.set_bool(STR("bInGenerateOverlapEvents"), 0, false) ||
            !enable.param<Byte>(STR("NewType"), 0, 1) || !mode || !response ||
            !read_pawn.param<Byte>(STR("Channel"), 0, 1)) return false;
        constexpr std::uint8_t pawn_channel = 2, block = 2, query_only = 1;
        resize.copy_at(0, extent);
        pawn.copy_at(0, pawn_channel);
        pawn.copy_at(1, block);
        enable.copy_at(0, query_only);
        read_pawn.copy_at(0, pawn_channel);
        resize.invoke(box);
        channel.invoke(box);   // WorldStatic
        responses.invoke(box); // Ignore
        pawn.invoke(box);
        overlaps.invoke(box);
        enable.invoke(box);
        actor->SetActorEnableCollision(true);
        read_mode.invoke(box);
        read_pawn.invoke(box);
        return mode->GetPropertyValueInContainer(read_mode.data.data()) == query_only &&
            response->GetPropertyValueInContainer(read_pawn.data.data()) == block;
    }

    Unreal::AActor* spawn_exit_wall(Unreal::UWorld* world, ResidentWall& wall, const Point& rotation)
    {
        auto* type = wall_engine::find<Unreal::UClass>(STR("/Script/Engine.TriggerBox"));
        if (!type) return nullptr;
        const Unreal::FVector at{wall.center.x, wall.center.y, wall.center.z};
        const Unreal::FRotator angles{rotation.x, rotation.y, rotation.z};
        auto* actor = world->SpawnActor(type, &at, &angles);
        if (!live_actor_for_wall(actor)) return nullptr;
        actor->SetActorEnableCollision(false);
        auto* box = wall_engine::object_field(actor, STR("RootComponent"));
        if (actor->GetClassPrivate() == type && actor->GetWorld() == world &&
            wall_engine::flag(actor, STR("bReplicates")) == false &&
            wall_engine::exact(box, wall_box_class) && box == wall_engine::object_field(actor, STR("CollisionComponent")) &&
            wall_engine::owner(box) == actor && configure_wall_collision(actor, box, wall.extent))
        {
            const auto center = wall_transform_part(box, wall_location_path);
            const auto extent = wall_transform_part(box, wall_extent_path);
            constexpr double tolerance_squared = .01;
            if (center && extent && (*center - wall.center).dot(*center - wall.center) < tolerance_squared &&
                (*extent - wall.extent).dot(*extent - wall.extent) < tolerance_squared)
            {
                actor->SetActorHiddenInGame(true);
                if (actor->GetActorEnableCollision()) return actor;
            }
        }
        actor->SetActorEnableCollision(false);
        actor->K2_DestroyActor();
        return nullptr;
    }

    Unreal::UObject* resident_wall_box(Unreal::UObject* source)
    {
        auto* actor = static_cast<Unreal::AActor*>(source);
        if (!live_actor_for_wall(actor) || !actor->GetActorEnableCollision()) return nullptr;
        auto* parent = field<Unreal::FWeakObjectProperty>(actor, STR("ParentComponent"));
        if (parent && parent->GetPropertyValueInContainer(actor).Get()) return nullptr;
        auto* box = wall_engine::object_field(actor, STR("Box"));
        if (!wall_engine::exact(box, wall_box_class) || wall_engine::owner(box) != actor ||
            wall_engine::flag(box, STR("bGenerateOverlapEvents")) != true) return nullptr;
        return box;
    }

    bool within_wall_reach(const Point& center, const Point& extent, const Point& at)
    {
        const auto offset = at - center;
        const double reach = std::hypot(extent.x, extent.y, extent.z) + wall_discovery_distance;
        return offset.dot(offset) <= reach * reach;
    }

    std::optional<ResidentWall> read_resident_wall(Unreal::UWorld* world, Unreal::UObject* source,
                                                  Unreal::UObject* box, std::span<const Point> players)
    {
        if (!box) return {};
        const auto center = wall_transform_part(box, wall_location_path);
        const auto extent = wall_transform_part(box, wall_extent_path);
        if (!center || !extent || std::min({extent->x, extent->y, extent->z}) < 1 ||
            std::max({extent->x, extent->y, extent->z}) > 10000) return {};
        if (source->HasAnyFlags(Unreal::RF_WasLoaded)) players = players.first(1);
        if (!std::ranges::any_of(players, [&](const auto& at) { return within_wall_reach(*center, *extent, at); }) ||
            !active_exit_level(source, world)) return {};

        if (wall_engine::read_bool(box, STR("/Script/Engine.PrimitiveComponent:K2_IsQueryCollisionEnabled")) != true)
            return {};
        wall_engine::Call response{box, STR("/Script/Engine.PrimitiveComponent:GetCollisionResponseToChannel"), 2, 2};
        auto* result = response.param<Unreal::FByteProperty>(STR("ReturnValue"), 1, 1, true);
        if (!result || !response.param<Unreal::FByteProperty>(STR("Channel"), 0, 1)) return {};
        constexpr std::uint8_t pawn_channel = 2, ignore = 0;
        response.copy_at(0, pawn_channel);
        response.invoke(box);
        if (result->GetPropertyValueInContainer(response.data.data()) == ignore) return {};

        const auto* route = expanded_route(scope, source);
        if (route ? !is_expanded_exit(scope, source, world, *route) || !matches_expanded_exit(source, *route)
                  : !discover_exit(source, box, world)) return {};
        const auto turns = wall_transform_part(box, wall_rotation_path, wall_rotator);
        if (!turns) return {};
        return ResidentWall{source, box, {}, {}, *center, *extent, *turns, {}};
    }

    std::optional<WallRow> wall_row(const ResidentWall& wall)
    {
        const auto& center = wall.center;
        const auto& extent = wall.extent;
        const auto& rotation = wall.rotation;
        const std::array values{center.x, center.y, center.z, extent.x, extent.y, extent.z,
                                rotation.x, rotation.y, rotation.z};
        if (!std::ranges::all_of(values, [](double value) {
                return std::isfinite(value) && std::abs(value) <= wall_coordinate_limit;
            })) return {};
        WallRow row;
        std::ranges::transform(values, row.begin(), [](double value) {
            return static_cast<std::int32_t>(std::lround(value * wall_precision));
        });
        return row;
    }

    ResidentWall wall_from_row(const WallRow& row)
    {
        const auto point = [&](std::size_t index) {
            return Point{row[index] / wall_precision, row[index + 1] / wall_precision, row[index + 2] / wall_precision};
        };
        return {{}, {}, {}, {}, point(0), point(3), point(6), {}};
    }

    bool same_wall_shape(const ResidentWall& first, const ResidentWall& second)
    {
        const auto center = first.center - second.center, extent = first.extent - second.extent;
        const auto rotation = first.rotation - second.rotation;
        // Stock transforms can round-trip through the attachment graph.
        return center.dot(center) < .01 && extent.dot(extent) < .01 &&
            std::abs(std::remainder(rotation.x, 360.)) < .01 &&
            std::abs(std::remainder(rotation.y, 360.)) < .01 &&
            std::abs(std::remainder(rotation.z, 360.)) < .01;
    }

    std::optional<std::vector<WallRow>> parse_projected_walls(std::string_view payload)
    {
        if (payload.size() > 1536) return {};
        std::vector<WallRow> rows;
        if (payload == "-") return rows;
        while (!payload.empty() && rows.size() < max_projected_walls)
        {
            WallRow row{};
            const auto split = payload.find('|');
            auto value = payload.substr(0, split);
            for (std::size_t i = 0; i < row.size(); ++i)
            {
                const auto comma = value.find(',');
                if ((comma == value.npos) != (i == row.size() - 1)) return {};
                const auto column = value.substr(0, comma);
                std::int32_t axis{};
                const auto result = std::from_chars(column.data(), column.data() + column.size(), axis);
                const auto limit = i < 3 ? 1000000000 : i < 6 ? 1000000 : 36000;
                const auto minimum = i >= 3 && i < 6 ? 100 : -limit;
                if (column.empty() || result.ec != std::errc{} || result.ptr != column.data() + column.size() ||
                    axis < minimum || axis > limit) return {};
                row[i] = axis;
                if (comma != value.npos) value.remove_prefix(comma + 1);
            }
            if (!rows.empty() && row <= rows.back()) return {};
            rows.push_back(row);
            if (split == payload.npos) return rows;
            payload.remove_prefix(split + 1);
        }
        return {};
    }

    void publish_runtime_walls()
    {
        std::vector<WallRow> rows;
        for (const auto& wall : resident_walls.walls)
        {
            auto* source = wall.source.Get();
            if (!source || source->HasAnyFlags(Unreal::RF_WasLoaded)) continue;
            if (auto row = wall_row(wall)) rows.push_back(*row);
        }
        std::ranges::sort(rows);
        rows.erase(std::unique(rows.begin(), rows.end()), rows.end());
        auto& output = resident_walls.runtime_rows;
        if (rows.empty() && output.empty()) return;
        output.clear();
        for (const auto& row : std::span{rows}.first(std::min(rows.size(), max_projected_walls)))
        {
            if (!output.empty()) output.push_back('|');
            for (std::size_t i = 0; i < row.size(); ++i)
            {
                if (i) output.push_back(',');
                output.append(std::to_string(row[i]));
            }
        }
        if (output.empty()) output = "-";
    }

    void reconcile_projected_walls(Unreal::UWorld* world, const Point& at)
    {
        auto& state = resident_walls;
        const auto needs_wall = [&](const WallRow& row) {
            const auto shape = wall_from_row(row);
            return within_wall_reach(shape.center, shape.extent, at) &&
                std::ranges::none_of(state.walls, [&](const auto& local) { return same_wall_shape(local, shape); });
        };
        std::erase_if(state.projected_walls, [&](auto& wall) {
            const auto key = wall_row(wall);
            if (key && std::ranges::binary_search(state.projected_rows, *key) && needs_wall(*key) &&
                live_actor_for_wall(wall.blocker.Get())) return false;
            release_wall(wall);
            return true;
        });
        for (const auto& key : state.projected_rows)
        {
            if (!needs_wall(key) || std::ranges::any_of(state.projected_walls, [&](const auto& wall) {
                    return wall_row(wall) == key;
                })) continue;
            auto wall = wall_from_row(key);
            if (auto* blocker = spawn_exit_wall(world, wall, wall.rotation))
            {
                wall.blocker = blocker;
                state.projected_walls.push_back(std::move(wall));
            }
        }
    }

    void discover_resident_walls(Unreal::UWorld* world, const Point& at)
    {
        std::array<Point, max_remote_players + 1> positions{at};
        std::size_t count = 1;
        if (scope.host)
        {
            for (const auto& peer : scope.roster.players())
                if (auto* pawn = peer.pawn.Get(); live_object(pawn) && actor_world(pawn) == world)
                    positions[count++] = actor_position(pawn);
        }
        const auto players = std::span{positions}.first(count);
        std::erase_if(resident_walls.walls, [&](auto& wall) {
            auto* source = wall.source.Get();
            auto* box = resident_wall_box(source);
            if (box && box == wall.box.Get() && live_actor_for_wall(wall.blocker.Get()))
            {
                auto current = read_resident_wall(world, source, box, players);
                if (current && same_wall_shape(*current, wall)) return false;
            }
            if (scope.approach.actor.Get() == source) scope.approach = {};
            release_wall(wall);
            return true;
        });

        std::vector<Unreal::AActor*> actors;
        Unreal::UGameplayStatics::GetAllActorsOfClass(world, scope.exit_class, actors);
        constexpr std::size_t candidate_limit = 128;
        for (auto* actor : std::span{actors}.first(std::min(actors.size(), candidate_limit)))
        {
            if (std::ranges::any_of(resident_walls.walls, [actor](const auto& wall) { return wall.source.Get() == actor; }))
                continue;
            auto* box = resident_wall_box(actor);
            auto wall = read_resident_wall(world, actor, box, players);
            if (!wall) continue;
            const auto x = wall_transform_part(box, STR("/Script/Engine.SceneComponent:GetForwardVector"));
            const auto y = wall_transform_part(box, STR("/Script/Engine.SceneComponent:GetRightVector"));
            const auto z = wall_transform_part(box, STR("/Script/Engine.SceneComponent:GetUpVector"));
            if (!x || !y || !z) continue;
            wall->axes = {*x, *y, *z};
            if (auto* blocker = spawn_exit_wall(world, *wall, wall->rotation))
            {
                wall->blocker = blocker;
                resident_walls.walls.push_back(std::move(*wall));
            }
        }
        if (scope.host) publish_runtime_walls();
        else reconcile_projected_walls(world, at);
    }

    void observe_resident_walls(Unreal::UWorld* world, Unreal::UObject* pawn)
    {
        if (!world || !live_object(pawn) || !scope.exit_class || scope.authored_world.empty() ||
            scope.countdown || scope.scripted_dream || scope.world.Get() != world || scope.local.Get() != pawn ||
            scope.resident_id.empty() || !owns_local_pawn(scope, pawn))
        {
            clear_resident_walls();
            return;
        }
        if (resident_walls.world.Get() != world || resident_walls.pawn.Get() != pawn)
        {
            clear_resident_walls();
            resident_walls.world = world;
            resident_walls.pawn = pawn;
        }
        const auto now = Clock::now();
        if (!scope.host && (resident_walls.projected_visit != scope.resident_guest_visit ||
                            resident_walls.projected_expiry <= now) &&
            (!resident_walls.projected_rows.empty() || !resident_walls.projected_walls.empty()))
        {
            for (auto& wall : resident_walls.projected_walls) release_wall(wall);
            resident_walls.projected_walls.clear();
            resident_walls.projected_rows.clear();
        }
        const auto position = actor_position(pawn);
        if (!position.finite()) return;
        const auto moved = position - resident_walls.scan_position;
        if (now >= resident_walls.scan_at || moved.dot(moved) >= wall_rescan_distance_squared)
        {
            // Arrivals and large position corrections can land inside the discovery radius between scans.
            resident_walls.scan_at = now + std::chrono::milliseconds(600);
            resident_walls.scan_position = position;
            discover_resident_walls(world, position);
        }
        if (!scope.host) return;

        auto* capsule = wall_engine::object_field(pawn, STR("CapsuleComponent"));
        ResidentWall* nearest{};
        double distance = wall_approach_distance;
        for (auto& wall : resident_walls.walls)
        {
            const auto gap = wall.distance_to(position);
            if (gap >= distance) continue;
            nearest = &wall;
            distance = gap;
        }
        const bool host_ready = nearest && host_is_ready(pawn);
        const bool together = host_ready && allows_distance_from(scope, position);
        auto* source = nearest ? nearest->source.Get() : nullptr;
        const bool crossing = nearest && scope.crossing.ticket && scope.crossing.actor.Get() == source;
        const bool allow = crossing || (host_ready && (together || approaching(source, position)));
        for (auto& wall : resident_walls.walls)
        {
            auto* blocker = wall.blocker.Get();
            auto* ignored = wall.ignored_capsule.Get();
            auto* desired = allow && &wall == nearest ? capsule : nullptr;
            if (ignored == desired) continue;
            if (ignored && !ignore_exit_wall(ignored, blocker, false)) continue;
            wall.ignored_capsule.Reset();
            if (desired && ignore_exit_wall(desired, blocker, true)) wall.ignored_capsule = desired;
        }
        if (together && nearest->ignored_capsule.Get() == capsule && capsule)
            scope.approach = {source, position, now + approach_ttl};
        else if (!allow)
            scope.approach = {};

        if (host_ready && !allow && distance <= wall_notice_distance && now >= resident_walls.notice_at)
        {
            resident_walls.notice_at = now + std::chrono::seconds(4);
            if (wall_engine::flag(scope.resident_controller.Get(), STR("Loading")) == false &&
                !env_flag("SILVERFISH_COOP_HEADLESS"))
            {
                silverfish::stock_alert::remove(resident_walls.popup.Get());
                resident_walls.popup = silverfish::stock_alert::show(pawn, STR("Move within 15 m of your teammates to travel."));
            }
        }
        else if (!nearest || allow || distance > wall_notice_distance)
        {
            silverfish::stock_alert::remove(resident_walls.popup.Get());
            resident_walls.popup.Reset();
        }
    }
