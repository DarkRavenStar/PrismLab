# Engine/Cmake/check_natvis.py
# Checks a .natvis file without a debugger: well-formed XML, the natvis namespace, and only the elements and attributes
# that the natvis schema allows where this project's views use them.
"""Usage: python -I Engine/Cmake/check_natvis.py <file.natvis> [...]

Exit code 0 when every file passes, 1 otherwise (each problem is printed as `<file>: <problem>`).
The element and attribute lists are the subset of the schema that ships with Visual Studio
(Common7/Packages/Debugger/Visualizers/natvis.xsd) used by the project's natvis files; a file that uses more is reported,
so the list grows only on purpose. A debugger session is still the final test.
"""
import argparse
import sys
import xml.etree.ElementTree as ElementTree

NAMESPACE = "http://schemas.microsoft.com/vstudio/debugger/natvis/2010"
# element -> (allowed attributes, required attributes, allowed children)
SCHEMA = {
    "AutoVisualizer": (set(), set(), {"Type"}),
    "Type": ({"Name", "Priority", "Inheritable"}, {"Name"}, {"DisplayString", "StringView", "Expand", "AlternativeType"}),
    "AlternativeType": ({"Name"}, {"Name"}, set()),
    "DisplayString": ({"Condition", "Optional"}, set(), set()),
    "StringView": ({"Condition", "Optional"}, set(), set()),
    "Expand": ({"HideRawView"}, set(), {"Item", "ArrayItems", "IndexListItems", "LinkedListItems", "TreeItems",
                                        "ExpandedItem", "Synthetic", "CustomListItems"}),
    "Item": ({"Name", "Condition", "Optional", "ExcludeView", "IncludeView"}, {"Name"}, set()),
    "ExpandedItem": ({"Condition", "Optional"}, set(), set()),
    "ArrayItems": ({"Condition", "Optional"}, set(), {"Size", "ValuePointer", "Direction", "Rank", "LowerBound"}),
    "IndexListItems": ({"Condition", "Optional"}, set(), {"Size", "ValueNode"}),
    "Size": ({"Condition", "Optional"}, set(), set()),
    "ValuePointer": ({"Condition", "Optional"}, set(), set()),
    "ValueNode": ({"Condition", "Optional", "Name"}, set(), set()),
    "CustomListItems": ({"Condition", "Optional", "MaxItemsPerView"}, set(), {"Variable", "Size", "Loop", "If", "Elseif",
                                                                             "Else", "Exec", "Item", "Break"}),
    "Variable": ({"Name", "InitialValue"}, {"Name", "InitialValue"}, set()),
    "Loop": ({"Condition"}, set(), {"If", "Elseif", "Else", "Exec", "Item", "Break", "Loop"}),
    "If": ({"Condition"}, {"Condition"}, {"If", "Elseif", "Else", "Exec", "Item", "Break", "Loop"}),
    "Elseif": ({"Condition"}, {"Condition"}, {"If", "Elseif", "Else", "Exec", "Item", "Break", "Loop"}),
    "Else": (set(), set(), {"If", "Elseif", "Else", "Exec", "Item", "Break", "Loop"}),
    "Exec": ({"Condition"}, set(), set()),
    "Break": ({"Condition"}, set(), set()),
    "Synthetic": ({"Name", "Condition", "Optional"}, {"Name"}, {"DisplayString", "StringView", "Expand"}),
}
TEXT_REQUIRED = {"Item", "DisplayString", "Size", "ValuePointer", "Exec", "ExpandedItem", "ValueNode"}


def local(tag):
    if not tag.startswith("{" + NAMESPACE + "}"):
        return None
    return tag[len(NAMESPACE) + 2:]


def check_element(element, path, problems):
    name = local(element.tag)
    if name is None:
        problems.append(f"{path}: element {element.tag} is not in the natvis namespace")
        return
    if name not in SCHEMA:
        problems.append(f"{path}: unknown element {name}")
        return
    allowed, required, children = SCHEMA[name]
    for attribute in element.attrib:
        if attribute not in allowed:
            problems.append(f"{path}/{name}: attribute {attribute} is not allowed")
    for attribute in required - set(element.attrib):
        problems.append(f"{path}/{name}: attribute {attribute} is missing")
    if name in TEXT_REQUIRED and not (element.text or "").strip():
        problems.append(f"{path}/{name}: the expression is empty")
    for child in element:
        child_name = local(child.tag)
        if child_name is not None and child_name not in children:
            problems.append(f"{path}/{name}: {child_name} is not allowed here")
        check_element(child, f"{path}/{name}", problems)


def check_file(path):
    problems = []
    try:
        root = ElementTree.parse(path).getroot()
    except (OSError, ElementTree.ParseError) as error:
        return [f"not well-formed XML: {error}"]
    if local(root.tag) != "AutoVisualizer":
        problems.append(f"root element is {root.tag}, not AutoVisualizer in the natvis namespace")
        return problems
    check_element(root, "", problems)
    return problems


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("files", nargs="+")
    options = parser.parse_args()
    failed = 0
    for path in options.files:
        problems = check_file(path)
        for problem in problems:
            print(f"{path}: {problem}")
        if problems:
            failed = 1
        else:
            print(f"{path}: ok")
    return failed


if __name__ == "__main__":
    sys.exit(main())
