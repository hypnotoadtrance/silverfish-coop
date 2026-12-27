"""Data exchanged between the native title widgets and the resident supervisor."""

from dataclasses import dataclass, field


def paged_heading(heading: str, index: int, count: int, page_size: int) -> str:
    if count <= page_size:
        return heading
    pages = (count + page_size - 1) // page_size
    return f"{heading} ({index + 1}/{pages})"


@dataclass(frozen=True, slots=True)
class Choice:
    key: str
    label: str
    avatar: str = field(default="", repr=False)
    detail: str = ""


@dataclass(frozen=True, slots=True)
class Field:
    key: str
    label: str
    value: str = field(default="", repr=False)
    password: bool = False


@dataclass(frozen=True, slots=True)
class Page:
    name: str
    heading: str
    choices: tuple[Choice, ...]
    fields: tuple[Field, ...] = ()
    note: str = ""
    focus: str = ""


@dataclass(frozen=True, slots=True)
class GuestCreation:
    """Open the stock character editor for the authenticated guest."""


@dataclass(frozen=True, slots=True)
class GuestCharacter:
    name: str
    appearance: str = field(repr=False)
    profile: str = field(repr=False)


@dataclass(frozen=True, slots=True)
class Selection:
    action: str
    host_settings: tuple[str, str, str] | None = field(default=None, repr=False)
    join_settings: tuple[str, str, str] | None = field(default=None, repr=False)
    direct_password: str | None = field(default=None, repr=False)
    stock_creator: bool = False
    stock_resume: bool = False
    steam_access: str | None = None
    friendly_fire: bool = False
    recover_host: bool = False
