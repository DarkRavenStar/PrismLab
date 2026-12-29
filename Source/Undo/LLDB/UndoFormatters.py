# Source/Undo/LLDB/UndoFormatters.py
"""Source/Undo/LLDB/UndoFormatters.py: LLDB formatters for the undo tree (undo::UndoHistory, UndoStep, UndoChange).

The same rows as these, for LLDB:
  - Source/Undo/Undo.natvis (Visual Studio, VS Code cppvsdbg).
  - Source/Undo/GDB/UndoPrinters.py (GDB).
LLDB is what macOS, Android Studio, CodeLLDB in VS Code and lldb-dap use.

Load it once per session:
    (lldb) command script import Source/Undo/LLDB/UndoFormatters.py
or from ~/.lldbinit, or for CodeLLDB in .vscode/launch.json:
    "initCommands": ["command script import ${workspaceFolder}/Source/Undo/LLDB/UndoFormatters.py"]

What it shows:
  - `frame variable history` then shows "current 4, saved 0, 5 steps, 4 changes, 96 bytes".
  - It expands to one child per step ("[step 4] <- current") and one per change ("[change 0] m_Roughness: 0.5 -> 0.25").
  - The old and new value are typed when the payload is a builtin: bool, integers, f32, f64, enums, text.

Layout of the code:
  - Plain functions that take Python numbers and bytes make the text of every row.
  - They are `step_summary`, `change_summary`, `history_summary` and `decode_payload`.
  - So `python -I Source/Undo/LLDB/UndoFormatters.py --selftest` checks them without a debugger.
  - The LLDB part below them only reads members and memory and calls those functions.

Vectors:
  - It reads them through their raw members, so it does not depend on LLDB's own std::vector formatter.
  - It knows the three layouts of std::vector this project meets: libc++ (Android), libstdc++ (Linux, MinGW) and the MSVC STL.
"""

import struct
import sys

try:
    import lldb
except ImportError:  # the pure functions and --selftest work without a debugger
    lldb = None

NO_STEP = 0xFFFFFFFF
MAX_TEXT_BYTES = 256  # longest payload text shown on a row; the rest is cut with "..."
MAX_ROWS = 100000  # rows of one table offered as children; a damaged count must not hang the debugger

# reflect::TypeCode name and byte size -> struct format of the value (little-endian machines, as the engine assumes).
_FORMATS = {
    ("BOOL", 1): "?",
    ("I8", 1): "b",
    ("I16", 2): "h",
    ("I32", 4): "i",
    ("I64", 8): "q",
    ("U8", 1): "B",
    ("U16", 2): "H",
    ("U32", 4): "I",
    ("U64", 8): "Q",
    ("F32", 4): "f",
    ("F64", 8): "d",
    ("ENUM", 1): "B",
    ("ENUM", 2): "H",
    ("ENUM", 4): "I",
    ("ENUM", 8): "Q",
}


# ---- Text of the rows (no debugger needed) ----------------------------------------------------------------------------


def step_summary(label, parent, change_count, time_ms):
    """The one-line text of an undo::UndoStep."""

    if parent == NO_STEP:
        return "%s  (root)" % label

    return "%s  parent %d  %d changes  at %d ms" % (label, parent, change_count, time_ms)


def change_summary(domain_name, op_name, path, target_index, target_generation, old_size, new_size):
    """The one-line text of an undo::UndoChange; `op_name` is "" when the domain does not name its ops."""

    op = (" " + op_name) if op_name else ""

    return "[%s]%s %s  target %d:%d  %d -> %d bytes" % (domain_name, op, path, target_index, target_generation, old_size, new_size)


def history_summary(current, saved, step_count, change_count, byte_count):
    """The one-line text of an undo::UndoHistory."""

    return "current %d, saved %s, %d steps, %d changes, %d bytes" % (
        current,
        "none" if saved == NO_STEP else str(saved),
        step_count,
        change_count,
        byte_count,
    )


def decode_payload(encoding, type_code, raw, size=None):
    """One side of a change as text: the characters for STRING, the typed value for a builtin, else the byte count.

    `encoding` is the PayloadEncoding name (BYTES, STRING, VECTOR), `type_code` the reflect::TypeCode name of the value
    type ("" when the change has none), `raw` the payload bytes, or their start when they are long: `size` is then the
    length of the whole payload.
    """

    if encoding == "STRING":
        text = bytes(raw[:MAX_TEXT_BYTES]).decode("utf-8", errors="replace")

        return '"%s%s"' % (text, "..." if len(raw) > MAX_TEXT_BYTES else "")

    if encoding == "BYTES":
        fmt = _FORMATS.get((type_code, len(raw)))

        if fmt is not None:
            value = struct.unpack("<" + fmt, bytes(raw))[0]

            return "%g" % value if fmt in ("f", "d") else str(value)

    return "%d bytes" % (len(raw) if size is None else size)


def row_count(element_count):
    """How many rows of a table of that many elements are offered as children."""

    return min(element_count, MAX_ROWS)


def change_row_name(index, path, old_text, new_text):
    """The name of a change child of the history: [change 0] m_Roughness: 0.5 -> 0.25."""

    return "[change %d] %s: %s -> %s" % (index, path, old_text, new_text)


def step_row_name(index, current):
    """The name of a step child of the history: [step 4] <- current."""

    return "[step %d]%s" % (index, "  <- current" if index == current else "")


# ---- LLDB side ----------------------------------------------------------------------------------------------------------

# (begin member path, end member path) of std::vector in each standard library; the first that exists is used.
_VECTOR_LAYOUTS = (
    (("__begin_",), ("__end_",)),  # libc++
    (("_M_impl", "_M_start"), ("_M_impl", "_M_finish")),  # libstdc++
    (("_Mypair", "_Myval2", "_Myfirst"), ("_Mypair", "_Myval2", "_Mylast")),  # MSVC STL
)


def _member(value, *names):
    for name in names:
        value = value.GetChildMemberWithName(name)

        if not value.IsValid():
            return None

    return value


def _unsigned(value, name):
    child = value.GetChildMemberWithName(name)

    return child.GetValueAsUnsigned() if child.IsValid() else 0


def _text(value):
    """A fixed char array member as a Python string, up to its terminator."""

    data = value.GetData()
    error = lldb.SBError()
    raw = data.ReadRawData(error, 0, data.GetByteSize())

    return bytes(raw).split(b"\0", 1)[0].decode("utf-8", errors="replace")


def _vector(vector):
    """(first element's address, element count, element SBType) of a std::vector SBValue, or (0, 0, None)."""

    vector = vector.GetNonSyntheticValue()

    for begin_path, end_path in _VECTOR_LAYOUTS:
        begin = _member(vector, *begin_path)
        end = _member(vector, *end_path)

        if begin is None or end is None:
            continue

        element_type = begin.GetType().GetPointeeType()
        size = element_type.GetByteSize()
        first = begin.GetValueAsUnsigned()
        count = (end.GetValueAsUnsigned() - first) // size if size else 0

        return first, count, element_type

    return 0, 0, None


def _element(vector, index, name):
    first, count, element_type = _vector(vector)

    if index >= count:
        return None

    address = first + index * element_type.GetByteSize()

    return vector.CreateValueFromAddress(name, address, element_type)


def _read(value, address, size):
    """`size` bytes of the debuggee's memory at `address` (empty when it cannot be read)."""

    process = value.GetProcess()
    error = lldb.SBError()
    raw = process.ReadMemory(address, size, error) if size > 0 else b""

    return bytes(raw) if error.Success() else b""


def _payload(history, change, begin_name, size_name):
    arena, arena_size, _ = _vector(history.GetChildMemberWithName("m_Bytes"))
    begin = _unsigned(change, begin_name)
    size = _unsigned(change, size_name)

    if begin + size > arena_size:
        return "?"

    encoding = change.GetChildMemberWithName("m_Encoding").GetValue() or ""
    type_code = ""
    value_type = change.GetChildMemberWithName("m_ValueType")

    if value_type.IsValid() and value_type.GetValueAsUnsigned() != 0:
        type_code = (value_type.Dereference().GetChildMemberWithName("m_Type").GetValue() or "").split("::")[-1]

    raw = _read(history, arena + begin, min(size, MAX_TEXT_BYTES + 1))

    return decode_payload(encoding.split("::")[-1], type_code, raw, size)


def step_summary_provider(value, internal_dict):
    value = value.GetNonSyntheticValue()

    return step_summary(
        _text(value.GetChildMemberWithName("m_Label")),
        _unsigned(value, "m_Parent"),
        _unsigned(value, "m_ChangeCount"),
        _unsigned(value, "m_TimeMs"),
    )


def change_summary_provider(value, internal_dict):
    value = value.GetNonSyntheticValue()
    domain_name = "?"
    op_name = ""
    domain = value.GetChildMemberWithName("m_Domain")

    if domain.GetValueAsUnsigned() != 0:
        domain_value = domain.Dereference()
        domain_name = domain_value.GetChildMemberWithName("m_Name").GetSummary() or "?"
        domain_name = domain_name.strip('"')
        op_names = domain_value.GetChildMemberWithName("m_OpNames").GetValueAsUnsigned()
        op = _unsigned(value, "m_Op")

        if op_names != 0 and op < _unsigned(domain_value, "m_OpCount"):
            pointer_size = value.GetProcess().GetAddressByteSize()
            name_address = int.from_bytes(_read(value, op_names + op * pointer_size, pointer_size), "little")
            error = lldb.SBError()
            op_name = value.GetProcess().ReadCStringFromMemory(name_address, 64, error) if name_address else ""

    return change_summary(
        domain_name,
        op_name,
        _text(value.GetChildMemberWithName("m_Path")),
        _unsigned(value, "m_TargetIndex"),
        _unsigned(value, "m_TargetGeneration"),
        _unsigned(value, "m_OldSize"),
        _unsigned(value, "m_NewSize"),
    )


def history_summary_provider(value, internal_dict):
    value = value.GetNonSyntheticValue()

    return history_summary(
        _unsigned(value, "m_Current"),
        _unsigned(value, "m_Saved"),
        _vector(value.GetChildMemberWithName("m_Steps"))[1],
        _vector(value.GetChildMemberWithName("m_Changes"))[1],
        _vector(value.GetChildMemberWithName("m_Bytes"))[1],
    )


class UndoHistoryChildren:
    """Synthetic children of undo::UndoHistory: every step, then every change with its typed old and new value."""

    def __init__(self, value, internal_dict):
        self.value = value
        self.update()

    def update(self):
        self.step_count = row_count(_vector(self.value.GetChildMemberWithName("m_Steps"))[1])
        self.change_count = row_count(_vector(self.value.GetChildMemberWithName("m_Changes"))[1])

        return False

    def has_children(self):
        return True

    def num_children(self):
        return self.step_count + self.change_count

    def get_child_index(self, name):
        return -1

    def get_child_at_index(self, index):
        if index < self.step_count:
            current = _unsigned(self.value, "m_Current")

            return _element(self.value.GetChildMemberWithName("m_Steps"), index, step_row_name(index, current))

        index -= self.step_count
        change = _element(self.value.GetChildMemberWithName("m_Changes"), index, "")

        if change is None:
            return None

        old_text = _payload(self.value, change, "m_OldBegin", "m_OldSize")
        new_text = _payload(self.value, change, "m_NewBegin", "m_NewSize")

        row = _element(
            self.value.GetChildMemberWithName("m_Changes"),
            index,
            change_row_name(index, _text(change.GetChildMemberWithName("m_Path")), old_text, new_text),
        )

        return row


def __lldb_init_module(debugger, internal_dict):
    module = __name__
    debugger.HandleCommand('type summary add -w undo -F %s.step_summary_provider "undo::UndoStep"' % module)
    debugger.HandleCommand('type summary add -w undo -F %s.change_summary_provider "undo::UndoChange"' % module)
    # -e keeps the synthetic children listed under the summary line; without it LLDB prints the summary alone.
    debugger.HandleCommand('type summary add -w undo -e -F %s.history_summary_provider "undo::UndoHistory"' % module)
    debugger.HandleCommand('type synthetic add -w undo -l %s.UndoHistoryChildren "undo::UndoHistory"' % module)
    debugger.HandleCommand("type category enable undo")


# ---- Self test ----------------------------------------------------------------------------------------------------------


def _selftest():
    failures = []

    def check(name, got, want):
        if got != want:
            failures.append("%s: got %r, want %r" % (name, got, want))

    check("root", step_summary("Original", NO_STEP, 0, 0), "Original  (root)")
    check("step", step_summary("Move", 2, 1, 1500), "Move  parent 2  1 changes  at 1500 ms")

    check(
        "change named op",
        change_summary("graph", "ADD_NODE", "node 12", 12, 3, 0, 24),
        "[graph] ADD_NODE node 12  target 12:3  0 -> 24 bytes",
    )

    check(
        "change plain",
        change_summary("object fields", "", "m_Roughness", 0, 0, 4, 4),
        "[object fields] m_Roughness  target 0:0  4 -> 4 bytes",
    )

    check("history", history_summary(4, 0, 5, 4, 96), "current 4, saved 0, 5 steps, 4 changes, 96 bytes")
    check("history never saved", history_summary(1, NO_STEP, 2, 1, 8), "current 1, saved none, 2 steps, 1 changes, 8 bytes")
    check("f32", decode_payload("BYTES", "F32", struct.pack("<f", 0.25)), "0.25")
    check("f64", decode_payload("BYTES", "F64", struct.pack("<d", -1.5)), "-1.5")
    check("bool", decode_payload("BYTES", "BOOL", b"\x01"), "True")
    check("i32 negative", decode_payload("BYTES", "I32", struct.pack("<i", -7)), "-7")
    check("u8 enum", decode_payload("BYTES", "ENUM", b"\x02"), "2")
    check("u64", decode_payload("BYTES", "U64", struct.pack("<Q", 2**40)), str(2**40))
    check("string", decode_payload("STRING", "STRING", b"copper"), '"copper"')
    check("string cut", decode_payload("STRING", "", b"a" * (MAX_TEXT_BYTES + 1)), '"' + "a" * MAX_TEXT_BYTES + '..."')
    check("vector", decode_payload("VECTOR", "U32", b"\x00" * 12), "12 bytes")
    check("struct bytes", decode_payload("BYTES", "STRUCT", b"\x00" * 12), "12 bytes")
    check("no type", decode_payload("BYTES", "", b"\x00\x00\x00\x00"), "4 bytes")
    check("size mismatch", decode_payload("BYTES", "F32", b"\x00\x00"), "2 bytes")
    check("long bytes", decode_payload("BYTES", "", b"\x00" * (MAX_TEXT_BYTES + 1), 200000), "200000 bytes")
    check("rows", row_count(5), 5)
    check("rows capped", row_count(MAX_ROWS + 1), MAX_ROWS)
    check("bad utf-8", decode_payload("STRING", "", b"\xff"), '"�"')
    check("step row", step_row_name(4, 4), "[step 4]  <- current")
    check("step row other", step_row_name(3, 4), "[step 3]")
    check("change row", change_row_name(0, "m_Roughness", "0.5", "0.25"), "[change 0] m_Roughness: 0.5 -> 0.25")

    for failure in failures:
        print("FAIL", failure)

    print("undo_formatters selftest: %d failures" % len(failures))

    return 1 if failures else 0


if __name__ == "__main__":
    if "--selftest" in sys.argv[1:]:
        sys.exit(_selftest())

    print(__doc__)
