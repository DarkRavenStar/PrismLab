# engine/test/tools/convert_to_doctest.py
# Converts test files written for engine/test (TEST_CASE, TEST_CHECK, ...) to doctest.
"""Usage: python -I convert_to_doctest.py [--dry-run] <file.cpp|file.inl> [...]

Rewrites in place (UTF-8, line endings kept):
  #include <test/TestFramework.h>              ->  #include <doctest/doctest.h>
  TEST_CASE(Name)                     ->  TEST_CASE("Name")
  TEST_CHECK(c)                       ->  CHECK(c)
  TEST_CHECK_MESSAGE(c, text)             ->  CHECK_MESSAGE(c, text)
  TEST_REQUIRE(c)                     ->  REQUIRE(c)
A condition with a top-level && or || becomes CHECK((c)): doctest refuses to decompose those, and the extra parentheses
keep the old behaviour (no operand values in the failure text; split the check by hand where the values matter).
Also prints a warning for every line it could not convert with certainty (a macro whose parentheses do not balance).
After converting, link the test executable with engine::doctest instead of engine::test (engine_add_tests(... DOCTEST)).
"""
import re
import sys

RENAMES = {"TEST_CHECK_MESSAGE": "CHECK_MESSAGE", "TEST_CHECK": "CHECK", "TEST_REQUIRE": "REQUIRE"}
MACRO = re.compile(r"\b(TEST_CHECK_MESSAGE|TEST_CHECK|TEST_REQUIRE|TEST_CASE)\s*\(")


def close_of(text, open_index):
    """Index of the parenthesis that closes text[open_index], skipping strings and character literals; -1 if none."""
    depth = 0
    i = open_index
    while i < len(text):
        c = text[i]
        if c in "\"'":
            quote = c
            i += 1
            while i < len(text) and text[i] != quote:
                i += 2 if text[i] == "\\" else 1
        elif c in "([{":
            depth += 1
        elif c in ")]}":
            depth -= 1
            if depth == 0:
                return i
        i += 1
    return -1


def top_level(text, token):
    """True when text has token outside any bracket or string."""
    depth = 0
    i = 0
    while i < len(text):
        c = text[i]
        if c in "\"'":
            quote = c
            i += 1
            while i < len(text) and text[i] != quote:
                i += 2 if text[i] == "\\" else 1
        elif c in "([{":
            depth += 1
        elif c in ")]}":
            depth -= 1
        elif depth == 0 and text.startswith(token, i):
            return True
        i += 1
    return False


def first_comma(text):
    depth = 0
    i = 0
    while i < len(text):
        c = text[i]
        if c in "\"'":
            quote = c
            i += 1
            while i < len(text) and text[i] != quote:
                i += 2 if text[i] == "\\" else 1
        elif c in "([{":
            depth += 1
        elif c in ")]}":
            depth -= 1
        elif c == "," and depth == 0:
            return i
        i += 1
    return -1


def wrap(condition):
    return f"({condition.strip()})" if top_level(condition, "&&") or top_level(condition, "||") else condition


def convert(text, warnings):
    out = []
    position = 0
    for match in MACRO.finditer(text):
        if match.start() < position:
            continue
        open_index = match.end() - 1
        close = close_of(text, open_index)
        if close < 0:
            warnings.append(f"unbalanced parentheses after {match.group(1)} at offset {match.start()}")
            continue
        name = match.group(1)
        inner = text[open_index + 1:close]
        out.append(text[position:match.start()])
        line_start = text.rfind("\n", 0, match.start()) + 1
        if name == "TEST_CASE" and text[line_start:match.start()].lstrip().startswith("#define"):
            # Inside a macro the argument is a macro parameter, not a test name: quoting it would name every
            # test after the parameter. Leave it for a hand edit (stringize the parameter instead).
            warnings.append(f"TEST_CASE inside #define at offset {match.start()}: convert by hand")
            out.append(text[match.start():close + 1])
        elif name == "TEST_CASE":
            out.append(f'TEST_CASE("{inner.strip()}")')
        elif name == "TEST_CHECK_MESSAGE":
            comma = first_comma(inner)
            if comma < 0:
                warnings.append(f"TEST_CHECK_MESSAGE without a message at offset {match.start()}")
                out.append(text[match.start():close + 1])
            else:
                out.append(f"CHECK_MESSAGE({wrap(inner[:comma])},{inner[comma + 1:]})")
        else:
            out.append(f"{RENAMES[name]}({wrap(inner)})")
        position = close + 1
    out.append(text[position:])
    return "".join(out)


def main():
    arguments = sys.argv[1:]
    dry = "--dry-run" in arguments
    files = [a for a in arguments if not a.startswith("--")]
    if not files:
        sys.exit(__doc__)
    for path in files:
        with open(path, encoding="utf-8", newline="") as handle:
            text = handle.read()
        warnings = []
        result = convert(text, warnings)
        result = result.replace("#include <test/TestFramework.h>", "#include <doctest/doctest.h>")
        changed = result != text
        print(f"{path}: {'changed' if changed else 'unchanged'}" + ("".join(f"\n   warning: {w}" for w in warnings)))
        if changed and not dry:
            with open(path, "w", encoding="utf-8", newline="") as handle:
                handle.write(result)


if __name__ == "__main__":
    main()
