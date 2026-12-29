# Source/Undo/GDB/UndoPrinters.py
"""Source/Undo/GDB/UndoPrinters.py: GDB pretty-printers for the undo tree (undo::UndoHistory, UndoStep, UndoChange).

The same rows as Source/Undo/Undo.natvis, for GDB (Linux, MinGW, the VS Code cppdbg adapter with gdb).

Load it once per session:
    (gdb) source Source/Undo/GDB/UndoPrinters.py
or in .vscode/launch.json of a gdb configuration:
    "setupCommands": [{ "text": "source ${workspaceFolder}/Source/Undo/GDB/UndoPrinters.py" }]

Then `print history` shows "current 4, saved 0, 5 steps, 4 changes" and expands to [steps] and [changes], each change with
its old and new value typed when the payload is a builtin (bool, integers, f32, f64, enums, text).
Reads libstdc++'s std::vector layout (_M_impl._M_start / _M_finish).
"""

import gdb

NO_STEP = 0xFFFFFFFF
# Rows of one table offered as children, as Undo.natvis does (MaxItemsPerView = 1000): a history of hundreds of megabytes
# holds millions of changes, and gdb would build a Python value for each one.
MAX_ROWS = 1000


def _vector(value):
    """(start pointer, element count) of a libstdc++ std::vector."""

    impl = value["_M_impl"]
    start = impl["_M_start"]

    return start, int(impl["_M_finish"] - start)


def _text(chars):
    """A fixed char array as a Python string (up to the terminator)."""

    return chars.string(length=int(chars.type.sizeof)).split("\0", 1)[0]


def _typed(history, change, begin, size):
    """The payload [begin, begin + size) of the arena as a readable value."""

    arena, _ = _vector(history["m_Bytes"])
    address = arena + begin
    encoding = str(change["m_Encoding"]).split("::")[-1]

    if encoding == "STRING":
        return '"' + address.cast(gdb.lookup_type("char").pointer()).string(length=size) + '"'

    value_type = change["m_ValueType"]

    if int(value_type) != 0:
        code = str(value_type["m_Type"]).split("::")[-1]

        names = {
            ("F32", 4): "float",
            ("F64", 8): "double",
            ("BOOL", 1): "bool",
            ("I32", 4): "int",
            ("U32", 4): "unsigned int",
            ("ENUM", 4): "unsigned int",
            ("ENUM", 1): "unsigned char",
            ("U8", 1): "unsigned char",
            ("I8", 1): "signed char",
            ("U16", 2): "unsigned short",
            ("I16", 2): "short",
            ("U64", 8): "unsigned long long",
            ("I64", 8): "long long",
        }

        name = names.get((code, size))

        if name is not None:
            return str(address.cast(gdb.lookup_type(name).pointer()).dereference())

    return "%d bytes" % size


class UndoStepPrinter:
    def __init__(self, value):
        self.value = value

    def to_string(self):
        parent = int(self.value["m_Parent"])
        label = _text(self.value["m_Label"])

        if parent == NO_STEP:
            return "%s  (root)" % label

        return "%s  parent %d  %d changes  at %d ms" % (label, parent, int(self.value["m_ChangeCount"]), int(self.value["m_TimeMs"]))


class UndoChangePrinter:
    def __init__(self, value):
        self.value = value

    def to_string(self):
        domain = self.value["m_Domain"]
        name = domain["m_Name"].string() if int(domain) != 0 else "?"

        return "[%s] %s  target %d:%d  %d -> %d bytes" % (
            name,
            _text(self.value["m_Path"]),
            int(self.value["m_TargetIndex"]),
            int(self.value["m_TargetGeneration"]),
            int(self.value["m_OldSize"]),
            int(self.value["m_NewSize"]),
        )


class UndoHistoryPrinter:
    def __init__(self, value):
        self.value = value

    def to_string(self):
        _, steps = _vector(self.value["m_Steps"])
        _, changes = _vector(self.value["m_Changes"])
        _, size = _vector(self.value["m_Bytes"])
        saved = int(self.value["m_Saved"])

        return "current %d, saved %s, %d steps, %d changes, %d bytes" % (
            int(self.value["m_Current"]),
            "none" if saved == NO_STEP else str(saved),
            steps,
            changes,
            size,
        )

    def children(self):
        current = int(self.value["m_Current"])
        start, count = _vector(self.value["m_Steps"])

        for index in range(min(count, MAX_ROWS)):
            marker = "  <- current" if index == current else ""
            yield "[step %d]%s" % (index, marker), (start + index).dereference()

        start, count = _vector(self.value["m_Changes"])

        for index in range(min(count, MAX_ROWS)):
            change = (start + index).dereference()
            old = _typed(self.value, change, int(change["m_OldBegin"]), int(change["m_OldSize"]))
            new = _typed(self.value, change, int(change["m_NewBegin"]), int(change["m_NewSize"]))
            yield "[change %d] %s: %s -> %s" % (index, _text(change["m_Path"]), old, new), change


def _lookup(value):
    name = str(value.type.strip_typedefs().unqualified())

    if name == "undo::UndoHistory":
        return UndoHistoryPrinter(value)

    if name == "undo::UndoStep":
        return UndoStepPrinter(value)

    if name == "undo::UndoChange":
        return UndoChangePrinter(value)

    return None


gdb.pretty_printers.append(_lookup)
