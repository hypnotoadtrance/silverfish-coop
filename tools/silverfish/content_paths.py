"""Validate cooked Blueprint identities carried by the shared item paths."""

from functools import lru_cache
import re

from .native_map_preflight import valid_campaign_package


_ITEM = re.compile(r"/(?:[A-Za-z0-9_-]+/)+([A-Za-z0-9_-]+)\.\1_C")
_ASSET = re.compile(r"/(?:[A-Za-z0-9_-]+/)+([A-Za-z0-9_-]+)\.\1")
_QUEST = re.compile(r"[A-Za-z0-9_][A-Za-z0-9_.-]{0,95}")
_LEVEL_ACTOR = re.compile(r"(/[A-Za-z0-9_/]+)\.([A-Za-z0-9_]+):PersistentLevel\.[A-Za-z0-9_-]+")
TABLE_OBJECT_PATH_LIMIT = 180
_TABLE_LEAF = re.compile(r"[A-Za-z0-9_]+")


def actor_package(path: object) -> str | None:
    if isinstance(path, str) and len(path) <= 384 and (match := _LEVEL_ACTOR.fullmatch(path)):
        return match[1] if valid_campaign_package(match[1]) else None
    return None


def actor_source_map(source: object) -> str | None:
    if not isinstance(source, str) or len(source) > 568:
        return None
    return _actor_source_map(str.__str__(source))


@lru_cache(maxsize=2048)
def _actor_source_map(source: str) -> str | None:
    # An authored source stores its map in the string, including streamed sources.
    parent, separator, path = source.partition("|")
    if not separator:
        path = parent
    package = actor_package(path)
    if not package:
        return None
    if separator:
        return parent if valid_campaign_package(parent) and parent != package else None
    export = path.split(".", 1)[1].split(":", 1)[0]
    return package if package.rsplit("/", 1)[-1] == export else None


def quest_id(value: object) -> bool:
    return isinstance(value, str) and _QUEST.fullmatch(value) is not None and value.lower() != "none"


def table_object_path(path: object) -> bool:
    if not isinstance(path, str) or len(path) > TABLE_OBJECT_PATH_LIMIT:
        return False
    package, _, asset = path.partition(".")
    return valid_campaign_package(package) and _TABLE_LEAF.fullmatch(asset) is not None


def item_class_name(path: object, limit: int = 256) -> str | None:
    if isinstance(path, str) and len(path) <= limit:
        return _item_class_name(str.__str__(path))
    return None


@lru_cache(maxsize=2048)
def _item_class_name(path: str) -> str | None:
    if match := _ITEM.fullmatch(path):
        return match[1] + "_C"
    return None


def asset_name(path: object) -> str | None:
    if isinstance(path, str) and len(path) <= 256 and (match := _ASSET.fullmatch(path)):
        return match[1]
    return None


def named_actor(area: object, name: object, actor_class: str) -> bool:
    if not valid_campaign_package(area) or not isinstance(name, str):
        return False
    leaf = area.rsplit("/", 1)[-1]
    prefix = f"{actor_class} {area}.{leaf}:PersistentLevel.{actor_class}_"
    return name.startswith(prefix) and re.fullmatch(r"[0-9]{1,10}", name[len(prefix):]) is not None
