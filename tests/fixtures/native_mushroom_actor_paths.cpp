#include "world_path.hpp"

using silverfish::world_path::named_persistent_actor;

static_assert(named_persistent_actor(
    "/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P.CrossRoads_P:PersistentLevel.MushroomPatch_BP_C_9",
    "/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P", "MushroomPatch_BP_C"));
static_assert(named_persistent_actor(
    "/CommunityMaps/Forest-Edge.Forest-Edge:PersistentLevel.MushroomPatch_BP_C_1",
    "/CommunityMaps/Forest-Edge", "MushroomPatch_BP_C"));
static_assert(named_persistent_actor(
    "/CommunityMaps/Forest-Edge.Forest-Edge:PersistentLevel.Item_SpottedCap_C_321",
    "/CommunityMaps/Forest-Edge", "Item_SpottedCap_C"));
static_assert(!named_persistent_actor(
    "/CommunityMaps/Forest-Edge.Forest-Edge:PersistentLevel.MushroomPatch_BP_C_1",
    "/CommunityMaps/OtherMap", "MushroomPatch_BP_C"));
static_assert(!named_persistent_actor(
    "/CommunityMaps/Forest-Edge.OtherMap:PersistentLevel.MushroomPatch_BP_C_1",
    "/CommunityMaps/Forest-Edge", "MushroomPatch_BP_C"));
static_assert(!named_persistent_actor(
    "/CommunityMaps/Forest-Edge.Forest-Edge:PersistentLevel.OtherActor_C_1",
    "/CommunityMaps/Forest-Edge", "MushroomPatch_BP_C"));
static_assert(!named_persistent_actor(
    "/CommunityMaps/Forest-Edge.Forest-Edge:PersistentLevel.MushroomPatch_BP_C_1|alias",
    "/CommunityMaps/Forest-Edge", "MushroomPatch_BP_C"));
