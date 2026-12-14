# Tools/lint.py
"""Data-driven lint engine: every policy lives in Tools/lint_rules.toml (stdlib tomllib, no third-party packages).

Usage: python -IB Tools/lint.py                          # every enabled rule; exit code = number of failed rules
       python -IB Tools/lint.py --only acronyms,nesting  # some rules: acronyms functions (function_length) local_types
                                                         # nesting (control_nesting) hot_containers anonymous_namespaces <regex id>
       python -IB Tools/lint.py --update-baseline        # rewrite the baselines from today's tree; rows only shrink or go
       python -IB Tools/lint.py --init-baseline          # the same, and create a missing baseline file (never by accident)
       python -IB Tools/lint.py --selftest               # check the engine's judgements on synthetic input; reads no tree
       python -IB Tools/lint.py --python                 # never dispatch to the C++ engine (see below)

Tools/check.py imports this file for its lint step (run_rules) and its --function-baseline option. The C++ scanner is a brace
scanner over code with comments, literals and preprocessor lines blanked, not a C++ parser: a constructor whose initializer list
uses braces, a macro that expands to a function, or #if/#else branches that open different braces can be missed or misread;
the selftest pins the cases it does handle. In Python, anonymous_namespaces runs codeformat (built by Tools/check.py).

C++ engine: when prismlab_lint (Tools/Lint, a C++ port of the rules in CPP_RULES; anonymous_namespaces runs codeformat's pass
linked in) is found, a run over this repository's own tree and rules hands those rules to it and runs the rest (the regex
rules) here; the report is the same, line for line (Tools/Lint/Tests/parity.py proves it), only faster. Looked for:
PRISMLAB_LINT_EXE, then Tools/bin (a Release build copies it there; git-ignored, kept when build/ is deleted), then a
Tools/Lint/build binary, each only when newer than its sources, then <checkouts folder>/.tooling/prismlab_lint/prismlab_lint.exe.
--python, a missing binary, a protocol mismatch or any engine error runs everything in Python. Baseline updates and the
selftest always run in Python.
"""
import argparse
import importlib.util
import os
import re
import subprocess
import sys
import tempfile
import tomllib
from pathlib import Path

sys.dont_write_bytecode = True
ROOT = Path(__file__).resolve().parent.parent
RULES_FILE = ROOT / "Tools" / "lint_rules.toml"


class RulesError(ValueError):
    """A lint_rules.toml with an unknown key, a wrong type, a missing required key, a duplicate regex rule id or a folder that does
    not exist; or a baseline request that could grow a baseline. Its message names every problem."""


ANONYMOUS_NAMESPACE_LINE = "anonymous namespaces: "  # starts the line Tools/check.py report_lint prints
DUPLICATE_MARK = "#"  # the second definition of a name in one file is Name#2, the third Name#3 (#if/#else bodies, overloads)
RULE_ALIASES = {"functions": "function_length", "nesting": "control_nesting", "anonymous": "anonymous_namespaces"}
FUNCTION_RULES = ("function_length", "local_types", "control_nesting")
BUILT_IN_RULES = ("hot_containers", *FUNCTION_RULES, "acronyms")  # anonymous_namespaces runs last: its line ends the output
RESERVED_RULE_IDS = {*BUILT_IN_RULES, "anonymous_namespaces", *RULE_ALIASES}  # a [[regex_rules]] id may not take one of these

# The schema of lint_rules.toml: per table its required and optional keys and their kinds. A kind is a Python type, STRINGS
# (a list of strings), ("map", schema) (a table of tables keyed by free names) or ("list", schema) (an array of tables).
STRINGS = "list of strings"


def table_schema(required, optional=None):
    return {"required": required, "optional": {"enabled": bool, **(optional or {})}}


ALLOWED_ENTRY = {"required": {"max": int}, "optional": {"reason": str}}
SCHEMA = {
    "acronyms": table_schema({"preferred": STRINGS, "scan_dirs": STRINGS, "baseline": str},
                             {"check_filenames": bool, "check_declarations": bool, "exempt_parts": STRINGS}),
    "function_length": table_schema({"max_lines": int, "scan_dirs": STRINGS, "suffixes": STRINGS, "baseline": str},
                                    {"exempt_parts": STRINGS}),
    "control_nesting": table_schema({"max_depth": int}, {"allowed": ("map", ALLOWED_ENTRY)}),
    "local_types": table_schema({}, {"allowed": ("map", ALLOWED_ENTRY)}),
    "hot_containers": table_schema({"dirs": STRINGS, "suffixes": STRINGS, "banned": STRINGS}, {
        "exempt_parts": STRINGS,
        "max_uses": ("list", {"required": {"path": str, "name": str, "count": int}, "optional": {"reason": str}})}),
    "anonymous_namespaces": table_schema({"dirs": STRINGS, "pass_name": str, "max_allowed": int}, {"exempt_parts": STRINGS}),
    "format": {"required": {"dirs": STRINGS, "suffixes": STRINGS, "skip_folders": STRINGS}, "optional": {}},
    "regex_rules": ("list", table_schema({"id": str, "dirs": STRINGS, "pattern": str, "message": str}, {
        "description": str, "suffixes": STRINGS, "exempt_parts": STRINGS, "max_uses": int, "code_only": bool})),
}
REQUIRED_TABLES = tuple(name for name in SCHEMA if name != "regex_rules")  # the repository file must hold every table
FOLDER_KEYS = ("dirs", "scan_dirs")  # keys whose folders must exist under the root


def kind_ok(value, kind):
    if kind == STRINGS:
        return isinstance(value, list) and all(isinstance(item, str) for item in value)
    if kind is int:
        return isinstance(value, int) and not isinstance(value, bool)
    return isinstance(value, kind)


def check_table(where, table, schema, errors):
    """Appends to errors every unknown key, missing required key and value of the wrong kind of one table."""
    if not isinstance(table, dict):
        errors.append(f"{where} must be a table")
        return
    kinds = {**schema["required"], **schema["optional"]}
    unknown = sorted(set(table) - set(kinds))
    if unknown:
        errors.append(f"{where}: unknown key(s) {', '.join(unknown)} (allowed: {', '.join(sorted(kinds))})")
    errors.extend(f"{where}: missing required key {key}" for key in schema["required"] if key not in table)
    for key, value in table.items():
        kind = kinds.get(key)
        if isinstance(kind, tuple):
            check_nested(f"{where}.{key}", value, kind, errors)
        elif kind is not None and not kind_ok(value, kind):
            errors.append(f"{where}.{key} must be a {kind if kind == STRINGS else kind.__name__}, not {value!r}")


def check_nested(where, value, kind, errors):
    shape, schema = kind
    if shape == "map" and isinstance(value, dict):
        for name, entry in value.items():
            check_table(f'{where}."{name}"', entry, schema, errors)
    elif shape == "list" and isinstance(value, list):
        for index, entry in enumerate(value):
            check_table(f"{where}[{index}]", entry, schema, errors)
    else:
        errors.append(f"{where} must be {'a table of tables' if shape == 'map' else 'an array of tables'}")


def validate_rules(rules, root=None, required_tables=()):
    """Raises RulesError naming every problem of parsed rules: unknown tables or keys, missing required tables or keys, values of
    the wrong kind, duplicate [[regex_rules]] ids or ids that take a built-in rule's name, and (when root is given) any dirs /
    scan_dirs folder that does not exist under root. A typo never silently falls back to a default or scans nothing."""
    errors = [f"unknown table [{name}] (known: {', '.join(SCHEMA)})" for name in rules if name not in SCHEMA]
    errors += [f"missing table [{name}]" for name in required_tables if name not in rules]
    for name, value in rules.items():
        schema = SCHEMA.get(name)
        if isinstance(schema, tuple):
            check_nested(name, value, schema, errors)
        elif schema is not None:
            check_table(f"[{name}]", value, schema, errors)
    regex_rules = [rule for rule in rules.get("regex_rules", []) if isinstance(rule, dict) and isinstance(rule.get("id"), str)]
    seen = set()
    for rule in regex_rules:
        if rule["id"] in RESERVED_RULE_IDS:
            errors.append(f"regex_rules id {rule['id']!r} is the name of a built-in rule or alias: pick another")
        elif rule["id"] in seen:
            errors.append(f"regex_rules id {rule['id']!r} is used twice: ids must be unique")
        seen.add(rule["id"])
    if root is not None and not errors:
        tables = [(f"[{name}]", rules[name]) for name in rules if name != "regex_rules"]
        tables += [(f"regex_rules {rule['id']!r}", rule) for rule in regex_rules]
        errors += [f"{where} {key}: folder {folder!r} does not exist under {root}" for where, table in tables for key in FOLDER_KEYS
                   for folder in table.get(key, ()) if not (Path(root) / folder).is_dir()]
    if errors:
        raise RulesError("lint_rules.toml: " + "; ".join(errors))


def load_rules(path=RULES_FILE, root=ROOT):
    """The parsed and validated lint_rules.toml (RulesError when it is not valid, see validate_rules)."""
    rules = tomllib.loads(Path(path).read_text(encoding="utf-8"))
    validate_rules(rules, root, REQUIRED_TABLES)
    return rules


try:
    RULES = load_rules()
except RulesError as error:
    raise SystemExit(f"lint: {error}") from None
FUNCTION_LINES_MAX = RULES["function_length"]["max_lines"]
MAX_CONTROL_NESTING = RULES["control_nesting"]["max_depth"]


def parse_allowed(table):
    """{(path, qualified name): (most allowed, reason)} from {"path:name": {max = n, reason = "..."}}."""
    return {tuple(key.split(":", 1)): (entry["max"], entry.get("reason", "")) for key, entry in (table or {}).items()}


def scan_paths(root, dirs, suffixes, exempt_parts=()):
    """Files under root/dirs with one of suffixes, outside any folder named in exempt_parts, sorted per folder. A folder that does
    not exist is a RulesError, never a silent pass over nothing. Overlapping folders yield a file once, where it first appears."""
    exempt = set(exempt_parts)
    missing = [directory for directory in dirs if not (root / directory).is_dir()]
    if missing:
        raise RulesError(f"folder(s) {', '.join(map(repr, missing))} do not exist under {root}")
    seen = set()
    for directory in dirs:
        for path in sorted((root / directory).rglob("*")):
            if path.is_file() and (not suffixes or path.suffix in suffixes) and not exempt & set(path.relative_to(root).parts):
                key = path.relative_to(root).as_posix()
                if key not in seen:
                    seen.add(key)
                    yield path


def read_tree(root, paths):
    return {path.relative_to(root).as_posix(): path.read_text(encoding="utf-8", errors="replace") for path in paths}


def line_of(code, index):
    return code.count("\n", 0, index) + 1


RAW_STRING_PREFIXES = ("R", "u8R", "uR", "UR", "LR")
RAW_STRING_DELIMITER_MAX = 16  # the C++ limit


def blank_comments_and_literals(text):
    """text with comments, string literals (raw ones too) and character literals blanked to spaces, newlines kept so line numbers
    stay. A ' between two alphanumerics (1'000, 0x'FF) is a digit separator, not the start of a character literal."""
    out = list(text)
    length = len(text)

    def blank(start, stop):
        for index in range(start, min(stop, length)):
            if out[index] != "\n":
                out[index] = " "

    def quoted_end(start, quote):
        """Index just past the closing quote of the literal opened at start (or at the newline that ends an unclosed one)."""
        j = start + 1
        while j < length and text[j] not in (quote, "\n"):
            j += 2 if text[j] == "\\" else 1
        return min(j + 1, length) if j < length and text[j] == quote else min(j, length)

    i = 0
    while i < length:
        c = text[i]
        if text.startswith("//", i):
            end = text.find("\n", i)
            end = length if end < 0 else end
            blank(i, end)
            i = end
        elif text.startswith("/*", i):
            end = text.find("*/", i + 2)
            end = length if end < 0 else end + 2
            blank(i, end)
            i = end
        elif c == '"':
            start = i
            while start > 0 and (text[start - 1].isalnum() or text[start - 1] == "_"):
                start -= 1
            end = None
            if text[start:i] in RAW_STRING_PREFIXES:
                open_paren = text.find("(", i)
                delimiter = text[i + 1:open_paren] if open_paren >= 0 else None
                if delimiter is not None and len(delimiter) <= RAW_STRING_DELIMITER_MAX and not any(ch in delimiter for ch in ' \n"'):
                    close = text.find(")" + delimiter + '"', open_paren)
                    end = length if close < 0 else close + len(delimiter) + 2
            if end is None:
                end = quoted_end(i, '"')
            blank(i, end)
            i = end
        elif c == "'":
            if i > 0 and text[i - 1].isalnum() and i + 1 < length and text[i + 1].isalnum():
                i += 1  # digit separator
                continue
            end = quoted_end(i, "'")
            blank(i, end)
            i = end
        else:
            i += 1
    return "".join(out)


SCOPE_KEYWORD = re.compile(r"\b(namespace|struct|class|union|enum)\b")
TYPE_HEAD = re.compile(r"^(?:typedef\s+)?(struct|class|union|enum(?:\s+(?:class|struct))?)\b\s*(?:\[\[[^\]]*\]\]\s*)?(\w*)")
HEAD_PREFIX = re.compile(r"^\s*(?:(?:public|private|protected)\s*:(?!:)\s*|\[\[[^\]]*\]\]\s*)")
HEAD_NAME = re.compile(r"((?:[A-Za-z_]\w*\s*::\s*)*(?:~\s*)?[A-Za-z_]\w*|operator\s*(?:\(\s*\)|[^\s(]+))\s*$")
HEAD_CONTROL_WORDS = {"if", "for", "while", "switch", "catch", "return", "sizeof", "decltype", "alignof", "alignas", "static_assert",
                      "noexcept", "requires", "throw", "__declspec", "__attribute__"}
HEAD_TRAILER = re.compile(r"^(?:\s|const\b|volatile\b|noexcept\b|override\b|final\b|mutable\b|&&?)*$")
# A base clause may hold parenthesised groups nested two deep (Base<decltype(F(1))>), never a ; { or }.
BASE_CLAUSE = r"(?:[^;{}()]|\((?:[^;{}()]|\([^;{}()]*\))*\))*"
LOCAL_TYPE = re.compile(r"(?<![\w:])(enum\s+)?(struct|class|union)\s+(?:\[\[[^\]]*\]\]\s*|alignas\s*\([^()]*\)\s*)*(\w*)\s*"
                        r"(?:final\s*)?(?::(?!:)" + BASE_CLAUSE + r")?\{")
DUPLICATE_MARK = "#"  # the second definition of a name in one file is Name#2, the third Name#3 (#if/#else bodies, overloads)


def strip_preprocessor(code):
    """code with every preprocessor directive (continuation lines included) blanked to spaces, newlines kept."""
    return re.sub(r"^[ \t]*#(?:[^\n]*\\\n)*[^\n]*", lambda m: re.sub(r"[^\n]", " ", m.group(0)), code, flags=re.MULTILINE)


def matching_close(code, start, stop, open_char, close_char):
    """Index of the bracket closing the one at start (or stop - 1 when it never closes)."""
    depth = 0
    for index in range(start, stop):
        if code[index] == open_char:
            depth += 1
        elif code[index] == close_char:
            depth -= 1
            if depth == 0:
                return index
    return stop - 1


def strip_template_heads(head):
    """head without its leading `template <...>` clauses (nested angle brackets included)."""
    while True:
        match = re.match(r"\s*template\s*<", head)
        if not match:
            return head
        depth, index = 0, match.end() - 1
        while index < len(head):
            depth += {"<": 1, ">": -1}.get(head[index], 0)
            if depth == 0:
                break
            index += 1
        head = head[index + 1:]


def top_level_groups(head):
    """(open, close) index pairs of the parenthesised groups of head that are not inside another group."""
    groups, depth, start = [], 0, 0
    for index, char in enumerate(head):
        if char == "(":
            if depth == 0:
                start = index
            depth += 1
        elif char == ")" and depth > 0:
            depth -= 1
            if depth == 0:
                groups.append((start, index))
    return groups


def classify_head(head):
    """What the text before a `{` opens: ("function", qualified name), ("scope", type name or "") for a namespace, a class-like
    type or an extern "C" block (its body is scanned for functions), or (None, "") for anything else (initializers, statements)."""
    head = " ".join(head.split())
    while True:
        stripped = HEAD_PREFIX.sub("", head, count=1)
        if stripped == head:
            break
        head = stripped
    head = strip_template_heads(head).strip()
    plain = re.sub(r"\b(?:alignas|__declspec)\s*\([^()]*\)", "", head)
    type_head = TYPE_HEAD.match(plain)
    if type_head and "(" not in plain:
        return "scope", "" if type_head.group(1).startswith("enum") else type_head.group(2)
    if re.match(r"^(?:inline\s+)?namespace\b|^extern\b", head):
        return "scope", ""
    groups = top_level_groups(head)
    if not groups:
        return None, ""
    trailing_return = "->" in head[groups[0][1] + 1:]  # auto F() -> struct Result { is a function, not a type
    if SCOPE_KEYWORD.search(head[groups[-1][1] + 1:]) and not trailing_return:
        return "scope", ""  # a macro call before a namespace or type: VK_DEFINE_HANDLE(X) namespace render {
    if "=" in head[:groups[0][0]].replace("operator", "", 1) and "operator" not in head[:groups[0][0]]:
        return None, ""  # an initializer: auto x = F(...) { ... } or T table[] = {
    declarator_end = len(head)
    for index in range(groups[0][1] + 1, len(head) - 1):  # constructor initializer list or trailing return type
        if head[index] == ":" and head[index + 1] != ":" and head[index - 1] != ":" and not any(a < index < b for a, b in groups):
            declarator_end = index
            break
        if head.startswith("->", index) and not any(a < index < b for a, b in groups):
            declarator_end = index
            break
    declarator = head[:declarator_end]
    for open_index, close_index in reversed(top_level_groups(declarator)):
        prefix = declarator[:open_index].rstrip()
        trailer = re.sub(r"\b(?:noexcept|requires)\s*\(.*$", "", declarator[close_index + 1:])
        name = HEAD_NAME.search(prefix)
        if name is None or not HEAD_TRAILER.match(trailer):
            continue
        qualified = re.sub(r"\s+", "", name.group(1)) if not name.group(1).startswith("operator") else name.group(1)
        last = qualified.split("::")[-1]
        if last in HEAD_CONTROL_WORDS or (last.isupper() and len(last) > 1):
            return None, ""  # a statement, or a macro call (ALL_CAPS names are macros in this code base)
        return "function", qualified
    return None, ""


DECLARATION_TAIL = re.compile(r"=\s*(?:0|default|delete)\s*$")  # virtual void F() = 0;  Box(const Box&) = delete;
DECLARATION_EXTERN = re.compile(r"^\s*extern\b")  # extern "C" void F(); (the "C" is blanked)


def declared_function(head):
    """The name a body-less function declaration (the text before its `;`) declares, or "" when head is something else."""
    head = DECLARATION_EXTERN.sub("", DECLARATION_TAIL.sub("", head.rstrip()))
    kind, name = classify_head(head)
    return name if kind == "function" else ""


def scan_cpp(text):
    """(definitions, declarations) of the C++ text: definitions are [(qualified name, first line, last line, body)] of every
    function body, declarations [(qualified name, line)] of every body-less function declaration (`void F();`, `virtual F() = 0;`)
    at namespace, class or extern-block scope. Found by walking braces of the comment/literal/preprocessor-blanked text through
    namespaces, types and extern blocks (never into function bodies, so a lambda is part of its function and a call is never a
    declaration). Names of members defined or declared in their class carry the class: Type::Function."""
    code = strip_preprocessor(blank_comments_and_literals(text))
    found, declared = [], []

    def scan(start, stop, scope):
        index, head_start = start, start
        while index < stop:
            char = code[index]
            if char == ";":
                name = declared_function(code[head_start:index])
                if name:
                    first = head_start + len(code[head_start:index]) - len(code[head_start:index].lstrip())
                    declared.append((name if "::" in name or not scope else "::".join(scope + [name]), line_of(code, first)))
                head_start = index + 1
            elif char == "}":
                head_start = index + 1
            elif char == "{":
                end = matching_close(code, index, stop, "{", "}")
                kind, name = classify_head(code[head_start:index])
                if kind == "function":
                    qualified = name if "::" in name or not scope else "::".join(scope + [name])
                    found.append((qualified, code.count("\n", 0, index) + 1, code.count("\n", 0, end) + 1, code[index:end + 1]))
                elif kind == "scope":
                    scan(index + 1, end, scope + [name] if name else scope)
                head_start = end + 1
                index = end
            index += 1

    scan(0, len(code), [])
    return found, declared


def scan_functions(text):
    """[(qualified name, first line, last line, body)] for every function body in the C++ text (see scan_cpp)."""
    return scan_cpp(text)[0]


def local_type_names(body):
    """Names of the struct/class/union types defined inside a function body ("(unnamed)" for an anonymous one); enums are fine."""
    return [match.group(3) or "(unnamed)" for match in LOCAL_TYPE.finditer(body[1:]) if not match.group(1)]


CONTROL_HEAD = re.compile(r"(?:else\s+)?(?:if(?:\s+constexpr)?|for|while|switch)\s*\(")
CONTROL_LABEL = re.compile(r"^(?:default|[A-Za-z_]\w*)\s*:(?!:)\s*")
CONTROL_ATTRIBUTES = re.compile(r"(?:\s*\[\[[^\]]*\]\])+\s*$")  # if (x) [[likely]] {


def strip_leading_label(head):
    """Strip one leading `case <expr>:`, `default:`, or `<label>:` prefix, respecting `::` and ternary `? ... :`."""
    if head.startswith(("else", "do")):
        return None
    if re.match(r"^case\b", head):
        depth, i, n = 0, 4, len(head)
        while i < n:
            c = head[i]
            if c == "?":
                depth += 1
            elif c == ":":
                if i + 1 < n and head[i + 1] == ":":
                    i += 2
                    continue
                if depth == 0:
                    return head[i + 1:].lstrip()
                depth -= 1
            i += 1
        return None
    match = CONTROL_LABEL.match(head)
    return head[match.end():] if match else None


def is_control_head(head):
    """True when the text between the previous statement and a `{` opens an if / else / for / while / do / switch block. A chain
    of braceless heads (if (a) for (b) {) is one block: the brace belongs to the last head."""
    head = CONTROL_ATTRIBUTES.sub("", " ".join(head.split()))
    while True:
        stripped = strip_leading_label(head)
        if stripped is None:
            break
        head = stripped
    if head in ("else", "do"):
        return True
    if not head:
        return False  # a plain block or a case block
    while head:
        match = CONTROL_HEAD.match(head)
        if not match:
            return False
        close = matching_close(head, match.end() - 1, len(head), "(", ")")
        if head[close] != ")":
            return False
        head = head[close + 1:].strip()
    return True


def control_nesting(body):
    """(deepest control-flow nesting, line offset of the brace that reaches it from the body's first line) of a function body as
    scan_functions returns it (comments, literals and directives blanked, starting at its `{`). Braces inside an open parenthesis
    (Foo{1} in a condition, a lambda passed as an argument) never end the head of the statement around them."""
    deepest = [0, 0]

    def walk(start, stop, depth):
        index, head_start, parens = start, start, 0
        while index < stop:
            char = body[index]
            if char == "(":
                parens += 1
            elif char == ")":
                parens = max(parens - 1, 0)
            elif char in ";}" and parens == 0:
                head_start = index + 1
            elif char == "{":
                end = matching_close(body, index, stop, "{", "}")
                inner = depth
                if parens == 0 and is_control_head(body[head_start:index]):
                    inner = depth + 1
                    if inner > deepest[0]:
                        deepest[:] = [inner, body.count("\n", 0, index)]
                walk(index + 1, end, inner)
                if parens == 0:
                    head_start = end + 1
                index = end
            index += 1

    walk(1, len(body) - 1, 0)
    return tuple(deepest)


def judge_control_nesting(rows, allowed, max_depth=None):
    """(failures, notes) for function rows: a function nesting control flow deeper than max_depth (or than its allowance)
    fails; an allowance that is now too generous is a note asking to lower or drop it."""
    max_depth = MAX_CONTROL_NESTING if max_depth is None else max_depth
    failures, notes, deepest = [], [], {}
    for path, name, _, first, _, nesting in rows:
        depth, offset = nesting
        key = (path, name)
        deepest[key] = max(depth, deepest.get(key, 0))
        if depth > max(max_depth, allowed.get(key, (0, ""))[0]):
            failures.append(f"{path}:{first + offset}: {name} nests control flow {depth} deep, over the {max_depth}-level"
                            " limit: flatten it with early return / continue or a helper")
    for key, (depth, _) in sorted(allowed.items()):
        if deepest.get(key, 0) < depth:
            notes.append(f"{key[0]}: {key[1]} nests {deepest.get(key, 0)} deep now: lower or drop its [control_nesting] allowance")
    return failures, notes


def function_scan_paths(root=None, rule=None):
    """The production C++ files the function rules read: [function_length] scan_dirs without its exempt_parts."""
    rule = rule or RULES["function_length"]
    return scan_paths(ROOT if root is None else root, rule["scan_dirs"], tuple(rule["suffixes"]), rule.get("exempt_parts", ()))


def function_rows(files):
    """[(path, qualified name, line count, first line, local type names, (control nesting, line offset))] for every function of
    {relative path: text}. A name defined more than once in a file (overloads, #if/#else bodies) gets DUPLICATE_MARK and its
    ordinal from the second definition on, so a short one never borrows a long one's baseline row."""
    rows = []
    for relative, text in files.items():
        seen = {}
        for name, first, last, body in scan_functions(text):
            seen[name] = seen.get(name, 0) + 1
            identity = name if seen[name] == 1 else f"{name}{DUPLICATE_MARK}{seen[name]}"
            rows.append((relative, identity, last - first + 1, first, local_type_names(body), control_nesting(body)))
    return rows


def read_tsv(text, columns):
    """Rows (tuples of `columns` fields) of a tab-separated baseline; # starts a comment line."""
    rows = []
    for line in text.splitlines():
        if line.strip() and not line.startswith("#"):
            fields = line.split("\t")
            if len(fields) != columns:
                raise ValueError(f"baseline row needs {columns} tab-separated fields: {line!r}")
            rows.append(tuple(fields))
    return rows


def read_function_baseline(text):
    """{(path, qualified name): most lines allowed} from the baseline (path, name, lines)."""
    return {(path, name): int(lines) for path, name, lines in read_tsv(text, 3)}


def format_function_baseline(rows, max_lines=None):
    """The baseline file text for rows: every function over max_lines at its current count, longest first."""
    max_lines = FUNCTION_LINES_MAX if max_lines is None else max_lines
    longest = {}
    for path, name, lines, *_ in rows:
        if lines > max_lines:
            longest[(path, name)] = max(lines, longest.get((path, name), 0))
    header = (f"# Functions over {max_lines} lines that existed before the limit (Tools/lint.py function_length). A listed function may\n"
              "# not grow past its count; lower a count when the function shrinks and drop the row when it fits. Never add rows.\n")
    return header + "".join(f"{path}\t{name}\t{lines}\n" for (path, name), lines in sorted(longest.items(), key=lambda item: (-item[1], item[0])))


def judge_functions(rows, baseline, local_allowed, max_lines=None):
    """(failures, notes) for function rows: a function over max_lines that the baseline does not list or that grew past its row
    fails, a function-local type beyond its [local_types] allowance fails; a baseline row that is now too generous is a note."""
    max_lines = FUNCTION_LINES_MAX if max_lines is None else max_lines
    failures, notes, longest, local_counts = [], [], {}, {}
    for path, name, lines, first, local_types, *_ in rows:
        key = (path, name)
        longest[key] = max(lines, longest.get(key, 0))
        allowed = baseline.get(key)
        if lines > max_lines and allowed is None:
            failures.append(f"{path}:{first}: {name} is {lines} lines, over the {max_lines}-line limit: split it")
        elif lines > max_lines and lines > allowed:
            failures.append(f"{path}:{first}: {name} grew to {lines} lines, its baseline allows {allowed}: shrink it")
        for type_name in local_types:
            local_counts[key] = local_counts.get(key, 0) + 1
            if local_counts[key] > local_allowed.get(key, (0, ""))[0]:
                failures.append(f"{path}:{first}: {name} defines the local type {type_name}: move it to the anonymous namespace")
    for key, allowed in sorted(baseline.items()):
        current = longest.get(key)
        if current is None or current <= max_lines:
            notes.append(f"{key[0]}: {key[1]} is gone or fits now: drop its row from the function_length baseline")
        elif current < allowed:
            notes.append(f"{key[0]}: {key[1]} shrank to {current} lines: lower its function_length baseline row from {allowed}")
    return failures, notes


def hot_container_findings(relative, text, rule=None):
    """The banned container / mutex uses in one file of a hot module, as "path:line: std::name ..." lines. The first max_uses
    uses of a capped (file, name) pass, every use beyond them is flagged."""
    rule = rule or RULES["hot_containers"]
    banned = re.compile(r"\bstd\s*::\s*(" + "|".join(map(re.escape, rule["banned"])) + r")\b")
    caps = {(entry["path"], entry["name"]): entry["count"] for entry in rule.get("max_uses", [])}
    code = blank_comments_and_literals(text)
    found, seen = [], {}
    for match in banned.finditer(code):
        name = match.group(1)
        seen[name] = seen.get(name, 0) + 1
        if seen[name] > caps.get((relative, name), 0):
            found.append(f"{relative}:{line_of(code, match.start())}: std::{name} is banned in hot modules (see CONTRIBUTING.md)")
    return found


ACRONYM_WORD = re.compile(r"[A-Z]+(?=[A-Z][a-z])|[A-Z]?[a-z]+|[A-Z]+|\d+")  # UIScale -> UI Scale; UiScale -> Ui Scale
PASCAL_NAME = re.compile(r"[A-Z][A-Za-z0-9]*[a-z][A-Za-z0-9]*")
MACRO_WORD = r"(?:[A-Z][A-Z0-9_]*\s+)?"  # an export macro between the keyword and the name: class PRISMLAB_API Name
# A type declaration or definition: the name is followed by `{`, `;`, a base clause `:` or `final`. An elaborated type reference
# (class UiPanel* p;  void F(struct UiX a);) is followed by something else and is not a declaration.
TYPE_DECLARATION = re.compile(r"\b(?:enum\s+(?:class|struct)|class|struct|union|enum)\s+(?:\[\[[^\]]*\]\]\s*|alignas\s*\([^()]*\)\s*)*"
                              + MACRO_WORD + r"([A-Za-z_]\w*)\s*(?=\{|;|:(?!:)|final\b)")
ALIAS_DECLARATION = re.compile(r"\b(?:using|concept)\s+([A-Za-z_]\w*)\s*=")
# namespace A::inline B::C { and namespace A = B; (`using namespace A;` ends in `;` and is a reference, not a declaration).
NAMESPACE_DECLARATION = re.compile(r"\bnamespace\s+(?:\[\[[^\]]*\]\]\s*)*([A-Za-z_]\w*(?:\s*::\s*(?:inline\s+)?[A-Za-z_]\w*)*)\s*(?=\{|=)")
FRIEND_BEFORE = re.compile(r"\bfriend\s*$")  # friend class UiPanel; names a type declared elsewhere
FRIEND_LOOKBACK = 64  # characters before a type keyword searched for `friend` (room for a line break and indentation)


def acronym_problem(name, preferred):
    """"write UI, not Ui" when a PascalCase name spells a preferred acronym in title case, else ""."""
    if not PASCAL_NAME.fullmatch(name):
        return ""
    wrong = {acronym.capitalize(): acronym for acronym in preferred}
    bad = [word for word in ACRONYM_WORD.findall(name) if word in wrong]
    return ", ".join(f"write {wrong[word]}, not {word}" for word in dict.fromkeys(bad))


def acronym_findings(relative, text, rule):
    """[(path, kind, name, line, problem)] of one file: its PascalCase file name, and its PascalCase type, namespace (every part of
    a nested one), alias and function declarations and definitions (the last part of a qualified function name)."""
    found, preferred = [], rule["preferred"]

    def check(kind, name, line):
        problem = acronym_problem(name, preferred)
        if problem:
            found.append((relative, kind, name, line, problem))

    if rule.get("check_filenames", True):
        check("file", Path(relative).name.split(".")[0], 1)
    if not rule.get("check_declarations", True) or Path(relative).suffix not in (".h", ".hpp", ".cpp", ".inl"):
        return found
    code = strip_preprocessor(blank_comments_and_literals(text))
    named = [(match.start(), match.group(1)) for match in TYPE_DECLARATION.finditer(code) if not FRIEND_BEFORE.search(code, max(0, match.start() - FRIEND_LOOKBACK), match.start())]
    named += [(match.start(), match.group(1)) for match in ALIAS_DECLARATION.finditer(code)]
    named += [(match.start(), re.sub(r"^inline\s+", "", part.strip())) for match in NAMESPACE_DECLARATION.finditer(code)
              for part in match.group(1).split("::")]
    for start, name in sorted(named):
        check("type", name, line_of(code, start))
    definitions, declarations = scan_cpp(text)
    functions = [(qualified, first) for qualified, first, _, _ in definitions] + declarations
    for qualified, first in sorted(functions, key=lambda item: item[1]):
        check("function", qualified.split("::")[-1].lstrip("~ "), first)
    return found


def format_acronym_baseline(keys):
    header = ("# PascalCase names that spelled an acronym in title case before Tools/lint.py acronyms existed (path, kind, name).\n"
              "# Rename them and drop their rows; never add rows (python -IB Tools/lint.py --update-baseline only removes).\n")
    return header + "".join("\t".join(key) + "\n" for key in sorted(keys))


def judge_keyed(found, baseline, label):
    """(failures, notes) for findings keyed by their first three fields against a set baseline: a new key fails, a baseline key
    that is gone is a note asking to drop its row."""
    failures = [f"{path}:{line}: {kind} {name}: {problem}" for path, kind, name, line, problem in found if (path, kind, name) not in baseline]
    current = {(path, kind, name) for path, kind, name, *_ in found}
    notes = [f"{path}: {kind} {name} is fixed: drop its row from {label}" for path, kind, name in sorted(baseline - current)]
    return failures, notes


def regex_rule_findings(root, rule):
    """(failures, notes, summary) of one [[regex_rules]] table: more matches than max_uses fails and lists them all; a pattern that
    does not compile is one failure naming the rule, not a crash."""
    try:
        pattern = re.compile(rule["pattern"])
    except re.error as error:
        return [f"{rule['id']}: invalid pattern {rule['pattern']!r} in Tools/lint_rules.toml: {error}"], [], f"{rule['id']}: not run"
    found = []
    for relative, text in read_tree(root, scan_paths(root, rule["dirs"], tuple(rule.get("suffixes", ())), rule.get("exempt_parts", ()))).items():
        code = blank_comments_and_literals(text) if rule.get("code_only", True) else text
        found += [f"{relative}:{line_of(code, match.start())}: {rule['message']}" for match in pattern.finditer(code)]
    limit = rule.get("max_uses", 0)
    notes = [f"{rule['id']}: {len(found)} matches now: lower its max_uses from {limit}"] if len(found) < limit else []
    return (found if len(found) > limit else []), notes, f"{rule['id']}: {len(found)} matches ({limit} allowed)"


def judge_anonymous_namespaces(state, count, text, max_allowed=None):
    """(failed, line to print) for a count of .cpp files with an anonymous namespace inside a named one: more than max_allowed
    fails, so the number only goes down; state "skip" (no codeformat) is a note, "fail" a failure."""
    max_allowed = RULES["anonymous_namespaces"]["max_allowed"] if max_allowed is None else max_allowed
    if state != "ok":
        return state == "fail", f"{ANONYMOUS_NAMESPACE_LINE}not counted: {' '.join(text.split())[:300]}"
    found = f"{ANONYMOUS_NAMESPACE_LINE}{count} .cpp files have one inside a named namespace"
    if count > max_allowed:
        return True, f"{found}, {max_allowed} allowed: move the new one out (list in build/check-logs/lint-anonymous-namespace.log)"
    if count < max_allowed:
        return False, f"{found}: lower [anonymous_namespaces] max_allowed in Tools/lint_rules.toml from {max_allowed} to {count}"
    return False, f"{found}, as many as allowed"


def default_anonymous_counter():
    """Tools/check.py anonymous_namespace_report (it builds codeformat when needed), loaded by path."""
    spec = importlib.util.spec_from_file_location("check", Path(__file__).resolve().with_name("check.py"))
    check = sys.modules.get("check") or importlib.util.module_from_spec(spec)
    if "check" not in sys.modules:
        sys.modules["check"] = check
        spec.loader.exec_module(check)
    return check.anonymous_namespace_report()


def selected_rules(rules, only):
    """The enabled rule names to run, in report order; `only` is a set of names (aliases allowed) or None for all. A built-in rule
    runs when its table is present; `enabled = false` turns any rule off, and asking for a disabled one with `only` is a
    RulesError, never a run."""
    tables = [(name, rules[name]) for name in BUILT_IN_RULES if name in rules]
    tables += [(rule["id"], rule) for rule in rules.get("regex_rules", [])]
    tables += [("anonymous_namespaces", rules["anonymous_namespaces"])] if "anonymous_namespaces" in rules else []
    names = [name for name, table in tables if table.get("enabled", True)]
    if only is None:
        return names
    wanted = {RULE_ALIASES.get(name, name) for name in only}
    disabled = sorted(wanted & {name for name, table in tables if not table.get("enabled", True)})
    if disabled:
        raise RulesError(f"lint rule(s) {', '.join(disabled)} are disabled (enabled = false in Tools/lint_rules.toml): not run")
    unknown = wanted - set(names)
    if unknown:
        raise RulesError(f"unknown lint rule(s) {', '.join(sorted(unknown))}; known: {', '.join(names)}")
    return [name for name in names if name in wanted]


BASELINE_RULES = ("function_length", "acronyms")  # the rules whose table names a baseline file

# The C++ engine (Tools/Lint). Bump CPP_ENGINE_PROTOCOL together with PROTOCOL_VERSION in Tools/Lint/Src/Main.cpp whenever a
# judgement or the report of a rule in CPP_RULES changes here, so an older binary is never used for the new rules.
CPP_ENGINE_PROTOCOL = 2
CPP_RULES = ("hot_containers", *FUNCTION_RULES, "acronyms", "anonymous_namespaces")
CPP_ENGINE_ENV = "PRISMLAB_LINT_EXE"
CPP_ENGINE_NAME = "prismlab_lint" + (".exe" if os.name == "nt" else "")
# its own sources, codeformat's (the anonymous_namespaces pass is linked in) and Tools/Common (both are built from it): a binary older than any of them is stale
CPP_ENGINE_SOURCES = (ROOT / "Tools" / "Lint" / "Src", ROOT / "Tools" / "CodeFormat" / "Formatter" / "Src",
                      ROOT / "Tools" / "Common")
TOOLS_BIN = ROOT / "Tools" / "bin"  # Release copies of prismlab_lint and codeformat (Docs/TOOLS.md), outside build/
CPP_ENGINE_BUILDS = [TOOLS_BIN / CPP_ENGINE_NAME] + [ROOT / "Tools" / "Lint" / "build" / folder / CPP_ENGINE_NAME for folder in
                                                     ("msvc/Release", "clang-cl/Release", "gcc")]
CPP_ENGINE_SHARED = ROOT.parent / ".tooling" / "prismlab_lint" / CPP_ENGINE_NAME  # beside the checkouts, shared by worktrees
CPP_ENGINE_TIMEOUT_SECONDS = 600
CPP_ENGINE_LAST_LINE = re.compile(r"^lint: (?:PASS|FAIL) \((\d+) failed rules\)$")
ENGINE_NOTES = []  # what the last run_rules dispatched where, for main()'s note on stderr


def find_cpp_engine():
    """The prismlab_lint to use, or None: PRISMLAB_LINT_EXE when set (None when it names no file), else the Tools/bin copy or
    a build-folder binary newer than every file of CPP_ENGINE_SOURCES (a stale one is skipped), else the shared copy in .tooling."""
    configured = os.environ.get(CPP_ENGINE_ENV)
    if configured:
        return Path(configured) if Path(configured).is_file() else None
    newest_source = max((path.stat().st_mtime for folder in CPP_ENGINE_SOURCES for path in folder.glob("*")), default=0)
    for candidate in CPP_ENGINE_BUILDS:
        if candidate.is_file() and candidate.stat().st_mtime >= newest_source:
            return candidate
    return CPP_ENGINE_SHARED if CPP_ENGINE_SHARED.is_file() else None


def parse_cpp_output(text):
    """(failed rules, report text without the closing `lint:` line) of prismlab_lint's stdout, or None when it does not end
    in that line."""
    lines = text.splitlines()
    match = CPP_ENGINE_LAST_LINE.match(lines[-1]) if lines else None
    return (int(match.group(1)), "".join(line + "\n" for line in lines[:-1])) if match else None


def run_cpp_engine(names, engine=None):
    """(failed rules, report text) of the C++ rules `names` run by prismlab_lint over ROOT, or None (with a note) when there
    is no usable binary or it fails: the caller then runs them in Python."""
    engine = engine or find_cpp_engine()
    if engine is None:
        ENGINE_NOTES.append("no prismlab_lint binary (build Tools/Lint): every rule ran in Python")
        return None
    command = [str(engine), "--root", str(ROOT), "--only", ",".join(names), "--protocol", str(CPP_ENGINE_PROTOCOL)]
    try:
        result = subprocess.run(command, capture_output=True, text=True, encoding="utf-8", errors="replace",
                                timeout=CPP_ENGINE_TIMEOUT_SECONDS)
    except (OSError, subprocess.TimeoutExpired) as error:
        ENGINE_NOTES.append(f"{engine} did not run ({error}): every rule ran in Python")
        return None
    parsed = parse_cpp_output(result.stdout) if result.returncode in (0, 1) else None
    if parsed is None:
        ENGINE_NOTES.append(f"{engine} failed (exit {result.returncode}: {' '.join(result.stderr.split())[:300]}): every rule "
                            "ran in Python")
        return None
    ENGINE_NOTES.append(f"{', '.join(names)} ran in C++ ({engine})")
    return parsed


def run_rules(root=ROOT, rules=None, only=None, anonymous_counter=default_anonymous_counter, update_baseline=False,
              init_baseline=False, engine="auto"):
    """Runs the selected rules over the tree at root. Returns (number of failed rules, output text); the anonymous-namespace
    line, when that rule runs, is the last line. update_baseline rewrites each baseline to today's rows that it already holds:
    rows only shrink. A missing baseline file is a RulesError then (a deleted baseline must never turn today's violations into
    accepted debt); init_baseline creates a missing one with every current row (and shrinks the existing ones). Invalid rules
    (see validate_rules) are a RulesError before anything runs or is written. engine "auto" hands the rules of CPP_RULES to
    prismlab_lint when the run is over this repository's tree and rules and changes no baseline (see run_cpp_engine);
    "python" never does."""
    is_repository_run = rules is None and Path(root) == ROOT
    rules = RULES if rules is None else rules
    validate_rules(rules, root)
    names = selected_rules(rules, only)
    update_baseline = update_baseline or init_baseline
    missing = [rules[name]["baseline"] for name in BASELINE_RULES if name in names and not (root / rules[name]["baseline"]).is_file()]
    if update_baseline and missing and not init_baseline:
        raise RulesError(f"baseline file(s) {', '.join(missing)} missing: restore them (git checkout), or pass --init-baseline to "
                         "create a brand-new baseline holding every current violation")
    failed, lines, anonymous_line = 0, [], []
    ENGINE_NOTES.clear()
    cpp_names = [name for name in names if name in CPP_RULES]
    if engine == "auto" and is_repository_run and not update_baseline and cpp_names:
        cpp = run_cpp_engine(cpp_names)
        if cpp is not None:
            failed += cpp[0]
            cpp_lines = cpp[1].splitlines()
            # the anonymous-namespace line ends the report (Tools/check.py reads it there), after the Python regex rules
            anonymous_line = [line for line in cpp_lines if line.startswith(ANONYMOUS_NAMESPACE_LINE)]
            lines.extend(line for line in cpp_lines if not line.startswith(ANONYMOUS_NAMESPACE_LINE))
            names = [name for name in names if name not in cpp_names]

    def report(name, failures, notes, summary):
        nonlocal failed
        failed += bool(failures)
        lines.extend(failures + notes + [summary])

    function_rule = rules.get("function_length", {})
    if set(FUNCTION_RULES) & set(names):
        files = read_tree(root, function_scan_paths(root, function_rule))
        rows = function_rows(files)
    if "hot_containers" in names:
        rule = rules["hot_containers"]
        found = [line for path in scan_paths(root, rule["dirs"], tuple(rule["suffixes"]), rule.get("exempt_parts", ()))
                 for line in hot_container_findings(path.relative_to(root).as_posix(), path.read_text(encoding="utf-8", errors="replace"), rule)]
        report("hot_containers", found, [], f"hot containers: {len(found)} banned uses in {len(rule['dirs'])} hot modules")
    if "function_length" in names:
        path = root / function_rule["baseline"]
        baseline = read_function_baseline(path.read_text(encoding="utf-8")) if path.is_file() else {}
        if update_baseline:
            current = read_function_baseline(format_function_baseline(rows, function_rule["max_lines"]))
            kept = {key: min(lines, baseline.get(key, lines)) for key, lines in current.items() if key in baseline or not path.is_file()}
            path.write_bytes(format_function_baseline([(*key, lines) for key, lines in kept.items()], function_rule["max_lines"]).encode("utf-8"))
            baseline = kept
        failures, notes = judge_functions([row[:4] + ([],) + row[5:] for row in rows], baseline, {}, function_rule["max_lines"])
        over = sum(1 for row in rows if row[2] > function_rule["max_lines"])
        report("function_length", failures, notes, f"functions: {len(rows)} in {len(files)} files, {over} over "
               f"{function_rule['max_lines']} lines ({len(baseline)} baseline rows)")
    if "local_types" in names:
        allowed = parse_allowed(rules["local_types"].get("allowed"))
        failures, notes = judge_functions([row[:2] + (0,) + row[3:] for row in rows], {}, allowed)
        report("local_types", failures, notes, f"local types: {sum(len(row[4]) for row in rows)} function-local types ({len(allowed)} allowed)")
    if "control_nesting" in names:
        rule = rules["control_nesting"]
        allowed = parse_allowed(rule.get("allowed"))
        failures, notes = judge_control_nesting(rows, allowed, rule["max_depth"])
        report("control_nesting", failures, notes, f"control nesting: deepest {max((row[5][0] for row in rows), default=0)}"
               f" (limit {rule['max_depth']}, {len(allowed)} allowed deeper)")
    if "acronyms" in names:
        rule = rules["acronyms"]
        found = [item for relative, text in read_tree(root, scan_paths(root, rule["scan_dirs"], (), rule.get("exempt_parts", ()))).items()
                 for item in acronym_findings(relative, text, rule)]
        path = root / rule["baseline"]
        baseline = set(read_tsv(path.read_text(encoding="utf-8"), 3)) if path.is_file() else set()
        if update_baseline:
            current = {item[:3] for item in found}
            baseline = current & baseline if path.is_file() else current
            path.write_bytes(format_acronym_baseline(baseline).encode("utf-8"))
        failures, notes = judge_keyed(found, baseline, Path(rule["baseline"]).name)
        report("acronyms", failures, notes, f"acronyms: {len(found)} title-case acronyms in PascalCase names ({len(baseline)} baseline rows)")
    for rule in rules.get("regex_rules", []):
        if rule["id"] in names and rule.get("enabled", True):
            report(rule["id"], *regex_rule_findings(root, rule))
    if "anonymous_namespaces" in names:
        is_failed, line = judge_anonymous_namespaces(*anonymous_counter(), rules["anonymous_namespaces"]["max_allowed"])
        failed += is_failed
        lines.append(line)
    lines.extend(anonymous_line)
    return failed, "".join(line + "\n" for line in lines)


def function_rule_expectations():
    """(name, found, expected) cases of the function-length, local-type and control-nesting rules for selftest(): what the brace scanner must see
    as a function (templates, members, constructors, macros, extern blocks, lambdas), what counts as a local type, the baseline
    judgement and the exempt folders."""
    def body(lines):
        return "void F()\n{\n" + "\tx();\n" * (lines - 2) + "}\n"

    def names(text):
        return [name for name, _, _, _ in scan_functions(text)]

    def lengths(text):
        return [last - first + 1 for _, first, last, _ in scan_functions(text)]

    def local_types(text):
        return [name for _, _, _, function_body in scan_functions(text) for name in local_type_names(function_body)]

    def judge(rows, baseline, allowed=None):
        failures, notes = judge_functions(rows, baseline, allowed or {})
        return len(failures), len(notes)

    def nesting(statements):
        return [control_nesting(function_body) for _, _, _, function_body in scan_functions("void F()\n{\n" + statements + "\n}\n")]

    def judge_nesting(depth, allowed=None):
        failures, notes = judge_control_nesting([("Source/A.cpp", "F", 9, 1, [], (depth, 2))], allowed or {})
        return len(failures), len(notes)

    long_row = ("Source/A.cpp", "F", FUNCTION_LINES_MAX + 1, 3, [])
    with tempfile.TemporaryDirectory() as folder:
        root = Path(folder)
        for relative in ("Source/X/Tests/A.cpp", "Source/X/Bench/B.cpp", "Source/X/C.cpp", "Source/X/D.txt"):
            (root / relative).parent.mkdir(parents=True, exist_ok=True)
            (root / relative).write_text("", encoding="utf-8")
        scanned = [path.relative_to(root).as_posix() for path in function_scan_paths(root)]
    return (
        ("a body is counted from its opening to its closing brace line", lengths(body(7)), [7]),
        ("a template function is a function", names("template <class T, typename U>\nT Get(T value)\n{\n\treturn value;\n}\n"), ["Get"]),
        ("a member defined in its class carries the class", names("struct Box\n{\npublic:\n\tint Size() const\n\t{\n\t\treturn 1;\n\t}\n};\n"),
         ["Box::Size"]),
        ("an out-of-line member keeps its qualified name", names("void Box::Grow(int a)\n{\n}\n"), ["Box::Grow"]),
        ("a constructor with an initializer list", names("Box::Box(int a) : m_A(a), m_B(F(a))\n{\n}\n"), ["Box::Box"]),
        ("a macro call before a namespace is not a function", names("VK_DEFINE_HANDLE(X)\nnamespace render\n{\nvoid F()\n{\n}\n}\n"), ["F"]),
        ("an ALL_CAPS macro with a brace body is not a function", names("META_STRUCT(Foo)\n{\n\tint a;\n};\n"), []),
        ("an initializer is not a function", names("const int TABLE[] = { F(1), 2 };\nauto g = [](int a) { return a; };\n"), []),
        ("functions inside extern \"C\" are found", names('extern "C"\n{\nvoid F()\n{\n}\n}\n'), ["F"]),
        ("braces in strings, comments and directives do not count",
         lengths('#define OPEN {\nvoid F()\n{\n\tconst char* a = "{";\n\t// }\n\tchar b = \'}\';\n}\n'), [5]),
        ("a lambda stays part of its function", names("void F()\n{\n\tauto g = []() {\n\t\treturn 1;\n\t};\n}\n"), ["F"]),
        ("a trailing return type naming a struct is a function",
         names("auto F() -> struct Result\n{\n\tstruct Local\n\t{\n\t};\n\treturn {};\n}\n"), ["F"]),
        ("a local struct under a trailing struct return type is found",
         local_types("auto F() -> struct Result\n{\n\tstruct Local\n\t{\n\t};\n\treturn {};\n}\n"), ["Local"]),
        ("noexcept and a trailing return type", names("auto F(int a) noexcept -> int\n{\n\treturn a;\n}\n"), ["F"]),
        ("an operator is a function", names("bool operator==(A a, A b)\n{\n\treturn true;\n}\n"), ["operator=="]),
        ("an aligned struct is a scope", names("struct alignas(16) Box\n{\n\tvoid F()\n\t{\n\t}\n};\n"), ["Box::F"]),
        ("a local struct is found", local_types("void F()\n{\n\tstruct Local\n\t{\n\t\tint a;\n\t};\n}\n"), ["Local"]),
        ("a local class with a base is found", local_types("void F()\n{\n\tclass D final : public Base\n\t{\n\t};\n}\n"), ["D"]),
        ("a local struct with decltype in its base is found",
         local_types("void F()\n{\n\tstruct Local : Base<decltype(G(1))>\n\t{\n\t};\n}\n"), ["Local"]),
        ("an unnamed local struct is found", local_types("void F()\n{\n\tstruct\n\t{\n\t\tint a;\n\t} pair;\n}\n"), ["(unnamed)"]),
        ("a struct inside a lambda is found", local_types("void F()\n{\n\tauto g = []() {\n\t\tunion U\n\t\t{\n\t\t};\n\t};\n}\n"), ["U"]),
        ("a local enum class is fine", local_types("void F()\n{\n\tenum class Mode\n\t{\n\t\tA\n\t};\n}\n"), []),
        ("an elaborated type name is fine", local_types('void F()\n{\n\tstruct stat info;\n\tstat("x", &info);\n}\n'), []),
        ("a struct named in a string is fine", local_types('void F()\n{\n\tconst char* a = "struct X { };";\n}\n'), []),
        ("a struct at namespace scope is fine", local_types("struct Box\n{\n\tint a;\n};\nvoid F()\n{\n}\n"), []),
        ("a function at the limit passes", judge([("Source/A.cpp", "F", FUNCTION_LINES_MAX, 1, [])], {}), (0, 0)),
        ("a new function over the limit fails", judge([long_row], {}), (1, 0)),
        ("a listed function at its count passes", judge([long_row], {("Source/A.cpp", "F"): FUNCTION_LINES_MAX + 1}), (0, 0)),
        ("a listed function that grew fails", judge([long_row], {("Source/A.cpp", "F"): FUNCTION_LINES_MAX}), (1, 0)),
        ("a listed function that shrank asks to lower its row", judge([long_row], {("Source/A.cpp", "F"): FUNCTION_LINES_MAX + 9}), (0, 1)),
        ("a listed function that is gone asks to drop its row", judge([], {("Source/A.cpp", "G"): 300}), (0, 1)),
        ("a local type fails", judge([("Source/A.cpp", "F", 9, 1, ["Local"])], {}), (1, 0)),
        ("an allowed local type passes", judge([("Source/A.cpp", "F", 9, 1, ["Local"])], {}, {("Source/A.cpp", "F"): (1, "why")}), (0, 0)),
        ("a local type beyond its allowance fails",
         judge([("Source/A.cpp", "F", 9, 1, ["A", "B"])], {}, {("Source/A.cpp", "F"): (1, "why")}), (1, 0)),
        ("repeated definitions get their own identity",
         [row[1] for row in function_rows({"Source/A.cpp": body(3) + body(4) + "void G()\n{\n}\n" + body(5)})], ["F", "F#2", "G", "F#3"]),
        ("a short repeat does not inherit a long definition's row",
         judge([long_row, ("Source/A.cpp", "F#2", FUNCTION_LINES_MAX + 1, 9, [])], {("Source/A.cpp", "F"): FUNCTION_LINES_MAX + 1}), (1, 0)),
        ("the baseline round-trips", read_function_baseline(format_function_baseline([long_row, ("Source/A.cpp", "G", 5, 9, [])])),
         {("Source/A.cpp", "F"): FUNCTION_LINES_MAX + 1}),
        ("Tests and Bench folders are exempt", scanned, ["Source/X/C.cpp"]),
        ("no control flow is depth 0", nesting("int a = 1;\n{\n\ta = 2;\n}"), [(0, 0)]),
        ("if / for / while / switch nest, the line is the deepest brace's",
         nesting("if (a)\n{\nfor (;;)\n{\nwhile (b)\n{\nswitch (c)\n{\n}\n}\n}\n}"), [(4, 8)]),
        ("an else-if chain stays one level", nesting("if (a) { } else if (b) { } else { if (c) { } }"), [(2, 1)]),
        ("do-while nests", nesting("do { if (a) { } } while (b);"), [(2, 1)]),
        ("case blocks and plain blocks add no level", nesting("switch (a) { case B::C: { if (b) { } break; } default: { { } } }"), [(2, 1)]),
        ("a labelled if is control", nesting("switch (a) { case 1: if (b) { } }"), [(2, 1)]),
        ("a ternary case label followed by if is control", nesting("switch (a) { case f ? 1 : 2: if (b) { } }"), [(2, 1)]),
        ("braces in a condition are not blocks", nesting("if (a == T{1}) { for (int v : {1, 2}) { } }"), [(2, 1)]),
        ("a lambda's control flow counts on top", nesting("if (a) { auto g = [] { if (b) { } }; }"), [(2, 1)]),
        ("a lambda argument's control flow counts on top", nesting("for (;;) { G([&] { while (x) { } }); }"), [(2, 1)]),
        ("a braceless chain is one level", nesting("if (a) for (;;) { }"), [(1, 1)]),
        ("initializer braces are not blocks", nesting("int t[] = { 1, 2 };\nFoo f{ 3 };\nreturn Foo{ 4 };"), [(0, 0)]),
        ("if constexpr and [[likely]] are control", nesting("if constexpr (A) { if (b) [[likely]] { } }"), [(2, 1)]),
        ("control flow in a comment or string does not count", nesting('// if (a) {\nconst char* s = "for (;;) {";'), [(0, 0)]),
        ("nesting at the limit passes", judge_nesting(MAX_CONTROL_NESTING), (0, 0)),
        ("nesting over the limit fails", judge_nesting(MAX_CONTROL_NESTING + 1), (1, 0)),
        ("an allowed deeper nesting passes", judge_nesting(MAX_CONTROL_NESTING + 1, {("Source/A.cpp", "F"): (MAX_CONTROL_NESTING + 1, "why")}), (0, 0)),
        ("nesting beyond its allowance fails", judge_nesting(MAX_CONTROL_NESTING + 2, {("Source/A.cpp", "F"): (MAX_CONTROL_NESTING + 1, "why")}), (1, 0)),
        ("an allowance that is too generous asks to lower it",
         judge_nesting(MAX_CONTROL_NESTING, {("Source/A.cpp", "F"): (MAX_CONTROL_NESTING + 1, "why")}), (0, 1)),
    )


def hot_container_expectations():
    def flagged(relative, text):
        return hot_container_findings(relative, text)

    return (
        ("a map in a hot module is flagged", flagged("Source/Core/X.h", "std::map<int, int> m;\n"),
         ["Source/Core/X.h:1: std::map is banned in hot modules (see CONTRIBUTING.md)"]),
        ("a mutex is flagged on its own line", len(flagged("Source/UI/X.cpp", "int a;\nstd::mutex m;\n")), 1),
        ("a comment or a string naming one is not", flagged("Source/UI/X.cpp", '// std::function\nchar* a = "std::set";\n/* std::mutex */\n'), []),
        ("an allowed cold site passes", flagged("Source/Core/StdAllocator.h", "std::unordered_map<int, int> m;\n"), []),
        ("a use beyond the cap in an allowed file is flagged",
         flagged("Source/Core/StdAllocator.h", "std::unordered_map<int, int> m;\nstd::unordered_map<int, int> n;\n"),
         ["Source/Core/StdAllocator.h:2: std::unordered_map is banned in hot modules (see CONTRIBUTING.md)"]),
        ("another container in an allowed file is flagged", len(flagged("Source/Render/GltfImport.cpp", "std::set<int> s;\n")), 1),
        ("whitespace inside std :: mutex is seen", len(flagged("Source/UI/X.cpp", "std :: mutex m;\n")), 1),
        ("a name split over lines is seen", flagged("Source/UI/X.cpp", "int a;\nstd\n::\nmutex m;\n"),
         ["Source/UI/X.cpp:2: std::mutex is banned in hot modules (see CONTRIBUTING.md)"]),
        ("a digit separator does not hide a mutex", len(flagged("Source/UI/X.cpp", "int a = 1'000; std::mutex x; auto b = 2'000;\n")), 1),
        ("a char literal is still blanked", flagged("Source/UI/X.cpp", "char a = '\"'; char b = 'x'; // std::mutex\n"), []),
        ("a raw string naming one is not flagged", flagged("Source/UI/X.cpp", 'auto a = R"x(std::mutex ")" std::set)x"; int b;\n'), []),
        ("code after a raw string is still seen", len(flagged("Source/UI/X.cpp", 'auto a = R"(std::map)"; std::mutex m;\n')), 1),
        ("shared_timed_mutex is flagged", len(flagged("Source/UI/X.cpp", "std::shared_timed_mutex m;\n")), 1),
        ("recursive_timed_mutex is flagged", len(flagged("Source/UI/X.cpp", "std::recursive_timed_mutex m;\n")), 1),
    )


SELFTEST_RULES = """
[acronyms]
preferred = ["UI", "ID", "IBL"]
scan_dirs = ["Source"]
exempt_parts = ["ThirdParty"]
baseline = "Tools/acronym_baseline.tsv"
[function_length]
max_lines = 5
scan_dirs = ["Source"]
suffixes = [".cpp"]
exempt_parts = ["Tests"]
baseline = "Tools/function_length_baseline.tsv"
[control_nesting]
max_depth = 1
allowed = { "Source/Deep.cpp:Deep" = { max = 2, reason = "selftest" } }
[local_types]
allowed = {}
[hot_containers]
dirs = ["Source"]
suffixes = [".cpp"]
banned = ["map"]
[anonymous_namespaces]
enabled = false
dirs = ["Source"]
pass_name = "move-anonymous-namespace"
max_allowed = 0
[[regex_rules]]
id = "no-printf"
dirs = ["Source"]
suffixes = [".cpp"]
pattern = '\\bprintf\\s*\\('
message = "printf: use the log layer"
max_uses = 1
"""


def tree_expectations():
    """Runs run_rules over a synthetic tree with SELFTEST_RULES: the TOML drives every rule, a custom regex rule works, and
    --update-baseline only ever removes rows."""
    rules = tomllib.loads(SELFTEST_RULES)
    with tempfile.TemporaryDirectory() as folder:
        root = Path(folder)
        (root / "Tools").mkdir()
        for relative, text in {"Source/UiPanel.cpp": "namespace Ui\n{\nstruct NodeId\n{\n};\n}\nint uiScale = 1;\n",
                               "Source/Deep.cpp": "void Deep()\n{\nif (a) { if (b) { } }\n}\n",
                               "Source/Log.cpp": 'void Log()\n{\n\tprintf("x");\n\t// printf("comment");\n}\n',
                               "Source/ThirdParty/IdThing.cpp": "struct UiVendor\n{\n};\n"}.items():
            (root / relative).parent.mkdir(parents=True, exist_ok=True)
            (root / relative).write_text(text, encoding="utf-8")
        refused = raised(lambda: run_rules(root, rules, update_baseline=True))
        created_by_refusal = sorted(path.name for path in (root / "Tools").iterdir())
        first = run_rules(root, rules, init_baseline=True)
        baseline = (root / "Tools" / "acronym_baseline.tsv").read_text(encoding="utf-8")
        (root / "Source" / "Log.cpp").write_text('void Log()\n{\n\tprintf("x");\n\tprintf("y");\n}\nvoid GpuIdle()\n{\n}\n', encoding="utf-8")
        second = run_rules(root, rules)
        (root / "Source" / "UiPanel.cpp").unlink()
        run_rules(root, rules, update_baseline=True)
        shrunk = (root / "Tools" / "acronym_baseline.tsv").read_text(encoding="utf-8")
        only = run_rules(root, rules, only={"no-printf"})
        deep_only = run_rules(root, rules, only={"nesting"})
        with_off = {**rules, "regex_rules": [*rules["regex_rules"], {**rules["regex_rules"][0], "id": "off", "enabled": False,
                                                                     "message": "the disabled rule ran"}]}
        off_full = run_rules(root, with_off)
        off_only = raised(lambda: run_rules(root, with_off, only={"off"}))
        bad_regex = run_rules(root, {"regex_rules": [{"id": "broken", "dirs": ["Source"], "pattern": "(unclosed", "message": "m"}]})
        typo_dir = raised(lambda: run_rules(root, {"regex_rules": [{"id": "r", "dirs": ["Sourse"], "pattern": "x", "message": "m"}]}))
        (root / "Tools" / "acronym_baseline.tsv").unlink()
        deleted = raised(lambda: run_rules(root, rules, update_baseline=True))
        deleted_stays_deleted = (root / "Tools" / "acronym_baseline.tsv").is_file()
    return (
        ("--update-baseline without a baseline file refuses", "pass --init-baseline" in refused, True),
        ("the refusal writes no baseline", created_by_refusal, []),
        ("a deleted baseline is not repopulated by --update-baseline", ("acronym_baseline.tsv" in deleted, deleted_stays_deleted),
         (True, False)),
        ("the first run with --init-baseline writes the debt and passes", first[0], 0),
        ("a disabled regex rule never runs in a full run", "the disabled rule ran" in off_full[1], False),
        ("--only of a disabled rule refuses instead of running it", "off are disabled" in off_only, True),
        ("an invalid regex pattern is one failed rule naming its id", (bad_regex[0], bad_regex[1].startswith("broken: invalid pattern")),
         (1, True)),
        ("a regex rule folder that does not exist is an error naming it", "'Sourse' does not exist" in typo_dir, True),
        ("the acronym baseline holds the file, namespace and type, not the camelCase local or ThirdParty",
         [line for line in baseline.splitlines() if not line.startswith("#")],
         ["Source/UiPanel.cpp\tfile\tUiPanel", "Source/UiPanel.cpp\ttype\tNodeId", "Source/UiPanel.cpp\ttype\tUi"]),
        ("a match over max_uses fails; GpuIdle spells no configured acronym", second[0], 1),
        ("the custom regex rule lists its matches", second[1].count("printf: use the log layer"), 2),
        ("a comment does not match the regex rule", "no-printf: 1 matches (1 allowed)" in first[1], True),
        ("the allowed deeper nesting passes", "Deep nests" in second[1], False),
        ("--update-baseline drops fixed rows and adds none", [line for line in shrunk.splitlines() if not line.startswith("#")], []),
        ("--only runs one rule", (only[0], only[1].strip().splitlines()[-1]), (1, "no-printf: 2 matches (1 allowed)")),
        ("the nesting alias works", deep_only[1].strip().startswith("control nesting:"), True),
    )


def raised(action):
    """The message of the RulesError action raises, or "" when it raises none (for selftest cases)."""
    try:
        action()
    except RulesError as error:
        return str(error)
    return ""


def config_expectations():
    """Schema and folder validation of lint_rules.toml: a typo is an error naming it, never a silent default."""
    def problem(text, root=None, required=()):
        return raised(lambda: validate_rules(tomllib.loads(text), root, required))

    regex = '[[regex_rules]]\nid = "{}"\ndirs = ["Source"]\npattern = "x"\nmessage = "m"\n'
    with tempfile.TemporaryDirectory() as folder:
        root = Path(folder)
        (root / "Source").mkdir()
        missing_dir = problem('[function_length]\nmax_lines = 9\nscan_dirs = ["Source", "Sorce"]\nsuffixes = [".cpp"]\nbaseline = "b"\n', root)
        present_dir = problem('[function_length]\nmax_lines = 9\nscan_dirs = ["Source"]\nsuffixes = [".cpp"]\nbaseline = "b"\n', root)
        scanned_missing = raised(lambda: list(scan_paths(root, ["Nope"], ())))
    return (
        ("an unknown key is an error naming it", "unknown key(s) max_line" in problem("[control_nesting]\nmax_depth = 3\nmax_line = 9\n"), True),
        ("an unknown table is an error naming it", "unknown table [acronym]" in problem("[acronym]\n"), True),
        ("a missing required key is an error", "missing required key max_depth" in problem("[control_nesting]\n"), True),
        ("a value of the wrong type is an error", "[control_nesting].max_depth must be a int" in problem('[control_nesting]\nmax_depth = "3"\n'), True),
        ("a bool is not an int", "max_depth must be a int" in problem("[control_nesting]\nmax_depth = true\n"), True),
        ("a misspelt allowance key is an error",
         "unknown key(s) mx" in problem('[local_types]\nallowed = { "A.cpp:F" = { mx = 1 } }\n'), True),
        ("a misspelt regex rule key is an error", "unknown key(s) dir" in problem('[[regex_rules]]\nid = "r"\ndir = ["S"]\npattern = "x"\nmessage = "m"\n'),
         True),
        ("the repository file must hold every table", "missing table [format]" in problem("", required=REQUIRED_TABLES), True),
        ("a scan folder that does not exist is an error naming it", "'Sorce' does not exist" in missing_dir, True),
        ("existing scan folders pass", present_dir, ""),
        ("scan_paths refuses a folder that does not exist", "'Nope'" in scanned_missing, True),
        ("regex rule ids are unique", "'dup' is used twice" in problem(regex.format("dup") + regex.format("dup")), True),
        ("a regex rule id may not take a built-in rule's name", "'acronyms' is the name of a built-in" in problem(regex.format("acronyms")), True),
        ("a regex rule id may not take an alias", "'nesting' is the name of a built-in" in problem(regex.format("nesting")), True),
        ("the repository rules are valid", raised(lambda: validate_rules(RULES, ROOT, REQUIRED_TABLES)), ""),
    )


# The acronym cases use their own preferred list, so editing [acronyms] preferred in lint_rules.toml never breaks the selftest.
SELFTEST_ACRONYMS = {"preferred": ["UI", "IBL", "IR", "ID", "GPU", "LOD", "JSON", "PNG"], "scan_dirs": ["Source"], "baseline": "b"}


def acronym_cases():
    preferred = SELFTEST_ACRONYMS["preferred"]

    def names(text, relative="Source/X/Code.cpp"):
        return [(kind, name) for _, kind, name, _, _ in acronym_findings(relative, text, SELFTEST_ACRONYMS)]

    return (
        ("a function declaration without a body is checked", names("void DrawUi();\n"), [("function", "DrawUi")]),
        ("member declarations are checked: pure virtual, override, deleted, constructors",
         names("class Panel\n{\npublic:\n\tvirtual void DrawUi() = 0;\n\tGpuBuffer* MakeGpu() const override;\n"
               "\tPanel(const Panel&) = delete;\n\tstatic int IdOf(int a);\n};\n"),
         [("function", "DrawUi"), ("function", "MakeGpu"), ("function", "IdOf")]),
        ("an extern or template declaration is checked",
         names('extern "C" void LoadPng(int a);\ntemplate <class T>\nT ReadJson(const char* a);\n'),
         [("function", "LoadPng"), ("function", "ReadJson")]),
        ("a call, a variable or a macro is not a declaration",
         names("META_DECLARE(UiThing);\nint value = MakeUi(1);\nvoid F()\n{\n\tDrawUi();\n\tauto g = GpuOf(2);\n}\n"), []),
        ("an elaborated type reference is not a declaration",
         names("void F(struct UiState* s);\nvoid G()\n{\n\tclass UiPanel* p = nullptr;\n\tenum IdKind k{};\n}\n"), []),
        ("a forward declaration, a base clause and final are declarations",
         names("class UiPanel;\nstruct GpuBuffer : Base\n{\n};\nclass IdTable final\n{\n};\nenum class PngMode : int;\n"),
         [("type", "UiPanel"), ("type", "GpuBuffer"), ("type", "IdTable"), ("type", "PngMode")]),
        ("friend and using-namespace name types declared elsewhere",
         names("using namespace Ui;\nclass Box\n{\n\tfriend class UiPanel;\n\tfriend struct\n\t\tGpuState;\n};\n"), []),
        ("every part of a nested namespace is checked",
         names("namespace Ir::Detail::inline Ui\n{\n}\nnamespace Json = Ir::Detail;\n"),
         [("type", "Ir"), ("type", "Ui"), ("type", "Json")]),
        ("UiPanel is flagged", acronym_problem("UiPanel", preferred), "write UI, not Ui"),
        ("UIPanel passes", acronym_problem("UIPanel", preferred), ""),
        ("camelCase uiScale is not checked", acronym_problem("uiScale", preferred), ""),
        ("Uint and Iron are other words", (acronym_problem("Uint32", preferred), acronym_problem("Iron", preferred)), ("", "")),
        ("GpuId names both acronyms", acronym_problem("GpuId", preferred), "write GPU, not Gpu, write ID, not Id"),
        ("GPUID and ALL_CAPS pass", (acronym_problem("GPUID", preferred), acronym_problem("UI_ID", preferred)), ("", "")),
        ("a PascalCase file name is checked", names("", "Source/X/IblBaker.cpp"), [("file", "IblBaker")]),
        ("types, namespaces, aliases and functions are checked",
         names("namespace Ir\n{\nclass PRISMLAB_API LodTable;\nusing JsonValue = int;\nenum class PngMode { };\n"
               "void Panel::DrawUi()\n{\n\tint uiScale = 0;\n}\n}\n"),
         [("type", "Ir"), ("type", "LodTable"), ("type", "JsonValue"), ("type", "PngMode"), ("function", "DrawUi")]),
        ("comments, strings and calls are not declarations", names('// class UiPanel\nvoid F()\n{\n\tDrawUi("struct UiX");\n}\n'), []),
    )


def acronym_expectations():
    """The acronym cases, plus one proving they hold with [acronyms] preferred of lint_rules.toml emptied."""
    saved = RULES["acronyms"]["preferred"]
    RULES["acronyms"]["preferred"] = []
    try:
        stable = all(found == expected for _, found, expected in acronym_cases())
    finally:
        RULES["acronyms"]["preferred"] = saved
    return (*acronym_cases(), ("the selftest ignores the live preferred list", stable, True))


def engine_expectations():
    """The C++ dispatch: prismlab_lint's output is parsed, and a missing or broken binary falls back to Python."""
    saved = os.environ.get(CPP_ENGINE_ENV)
    os.environ[CPP_ENGINE_ENV] = str(ROOT / "Tools" / "Lint" / "no-such-prismlab_lint.exe")
    try:
        missing = find_cpp_engine()
    finally:
        if saved is None:
            os.environ.pop(CPP_ENGINE_ENV)
        else:
            os.environ[CPP_ENGINE_ENV] = saved
    broken = run_cpp_engine(["acronyms"], ROOT / "Tools" / "Lint" / "no-such-prismlab_lint.exe")
    return (
        ("prismlab_lint's report and failed-rule count are parsed", parse_cpp_output("a\nb\nlint: FAIL (2 failed rules)\n"),
         (2, "a\nb\n")),
        ("output without the closing lint: line is refused", parse_cpp_output("a\n"), None),
        ("PRISMLAB_LINT_EXE naming no file means no C++ engine", missing, None),
        ("a binary that does not run falls back to Python", broken, None),
    )


def selftest_expectations():
    """Every (name, found, expected) case of this engine; Tools/check.py --selftest runs them too."""
    return (*config_expectations(), *hot_container_expectations(), *function_rule_expectations(), *acronym_expectations(),
            *tree_expectations(), *engine_expectations())


def selftest(label="lint"):
    failures = 0
    for name, found, expected in selftest_expectations():
        if found != expected:
            print(f"selftest failed: {name}: {found!r}, expected {expected!r}")
            failures += 1
    print(f"{label} selftest: " + ("failed" if failures else "ok"))
    return 1 if failures else 0


def main():
    for stream in (sys.stdout, sys.stderr):
        stream.reconfigure(errors="replace")
    parser = argparse.ArgumentParser(description="PrismLab data-driven lint (rules in Tools/lint_rules.toml)")
    parser.add_argument("--only", default="", help="comma list of rules to run (default: every enabled rule)")
    parser.add_argument("--update-baseline", action="store_true",
                        help="rewrite the baselines from today's tree; rows are only removed or lowered; a missing baseline file is an error")
    parser.add_argument("--init-baseline", action="store_true",
                        help="like --update-baseline, and also create a missing baseline file holding every current violation")
    parser.add_argument("--selftest", action="store_true", help="check the engine's own judgements and exit; reads no tree")
    parser.add_argument("--python", action="store_true", help="run every rule in Python, never in the C++ prismlab_lint")
    options = parser.parse_args()
    if options.selftest:
        return selftest()
    only = set(filter(None, options.only.split(","))) or None
    try:
        failed, output = run_rules(only=only, update_baseline=options.update_baseline, init_baseline=options.init_baseline,
                                   engine="python" if options.python else "auto")
    except RulesError as error:
        print(f"lint: FAIL: {error}", file=sys.stderr)
        return 1
    for note in ENGINE_NOTES:
        print(f"lint: engine: {note}", file=sys.stderr)
    print(output, end="")
    print(f"lint: {'FAIL' if failed else 'PASS'} ({failed} failed rules)")
    return failed


if __name__ == "__main__":
    sys.exit(main())
