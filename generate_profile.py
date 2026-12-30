"""Development only. Regenerate the data section of profile.blood from the NDK.

No project sources or build requests are inputs. Local Clang 18 development
headers provide candidate spellings; only the NDK driver decides their values.
"""

import os
import re
import subprocess
from collections import defaultdict
from pathlib import Path

CLANG = Path(os.environ["PP_NDK_BIN"]) / "clang"
BASIC = Path("/usr/lib/llvm-18/include/clang/Basic")
TARGETS = {
    "Arm64": ["--target=aarch64-none-linux-android24"],
    "Arm": ["--target=armv7-none-linux-androideabi24", "-march=armv7-a", "-mthumb"],
    "X86": ["--target=i686-none-linux-android24"],
    "X64": ["--target=x86_64-none-linux-android24"],
}
MARKER = "// Generated profile tables follow.\n"


def ndk(abi, lang, flags, source=""):
    return subprocess.check_output(
        [CLANG, *TARGETS[abi], "-x", lang, "-E", *flags, "-"], text=True, input=source
    )


def predefines(abi, lang, *flags):
    rows = set()
    for row in ndk(abi, lang, ["-dM", *flags]).splitlines():
        assert row.startswith("#define ")
        key, _, value = row[8:].partition(" ")
        assert key.isidentifier(), f"unexpected function macro: {key}"
        rows.add(f"{key}={value}")
    return rows


def def_tables(abi):
    # Select the modes without any separately switchable predefines.
    def base(lang, dialect):
        return predefines(abi, lang, "-std=" + dialect, "-fno-pic", "-fno-exceptions", "-fno-rtti") - {
            "__STRICT_ANSI__=1",
            "__NO_INLINE__=1",
        }

    c = base("c", "c17")
    cpp17 = base("c++", "c++17")
    cpp20 = base("c++", "c++20")
    cpp = cpp17 & cpp20
    common = c & cpp
    return {
        "common": common,
        "c": c - common,
        "cpp_common": cpp - common,
        "cpp17": cpp17 - cpp,
        "cpp20": cpp20 - cpp,
    }


def candidates():
    def names(pattern, *files):
        return {
            word
            for filename in files
            for word in re.findall(pattern, (BASIC / filename).read_text(), re.M)
        }

    keywords = names(
        r"^\w*(?:KEYWORD|TRAIT)\w*\(\s*(\w+)", "TokenKinds.def", "RegularKeywordAttrInfo.inc"
    )
    keywords |= names(r'^ALIAS\("(\w+)"', "TokenKinds.def")
    transforms = names(r"^TRANSFORM_TYPE_TRAIT_DEF\(\w+, (\w+)\)", "TransformTypeTraits.def")
    keywords |= {"__" + name for name in transforms}
    builtins = keywords | names(
        r"^\w*BUILTIN\(\s*(\w+)\b",
        "Builtins.def",
        "BuiltinsAArch64.def",
        "BuiltinsARM.def",
        "BuiltinsX86.def",
        "BuiltinsX86_64.def",
        "arm_neon.inc",
        "arm_fp16.inc",
    )
    builtins |= names(r"^\s*BTK(__\w+)", "Builtins.h")
    features = names(r"^(?:FEATURE|EXTENSION)\((\w+)", "Features.def")
    warnings = names(r"^DIAG_ENTRY\(\w+ /\* (\S+) \*/", "DiagnosticGroups.inc")
    attrs = defaultdict(set)
    for line in (BASIC / "AttrHasAttributeImpl.inc").read_text().splitlines():
        if syntax := re.search(r"::Syntax::AS_(\w+):", line):
            kind, scope = syntax[1], ""
        if vendor := re.search(r'ScopeName == "(\w+)"', line):
            scope = vendor[1] + "::"
        if attr := re.search(r'\.Case\("(\w+)"', line):
            attrs[kind].add(scope + attr[1])
    return {
        "__has_feature": features,
        "__has_extension": features,
        "__has_builtin": builtins,
        "__has_constexpr_builtin": builtins,
        "__has_attribute": attrs["GNU"],
        "__has_cpp_attribute": attrs["CXX11"],
        "__has_c_attribute": attrs["C23"],
        "__has_declspec_attribute": attrs["Declspec"],
        "__has_warning": {"-W" + warning for warning in warnings},
        "__is_identifier": keywords,
    }


def probe(abi, lang, flags):
    probes = []
    code = []
    for op, names in candidates().items():
        if op == ("__has_c_attribute" if lang == "c++" else "__has_cpp_attribute"):
            continue
        for name in sorted(names):
            arg = f'"{name}"' if op == "__has_warning" else name
            probes.append((op, name))
            code.append(f"{op}({arg})\n")
    values = ndk(abi, lang, ["-P", *flags], "".join(code)).split()
    assert len(values) == len(probes)
    return {query: int(value.rstrip("L")) for query, value in zip(probes, values)}


def query_tables(abi):
    modes = ("gnu17", "c17", "gnu++17", "c++17", "gnu++20", "c++20")
    supported = defaultdict(set)
    for mode in modes:
        table = probe(abi, "c++" if "++" in mode else "c", ["-std=" + mode])
        for (op, name), value in table.items():
            if op == "__has_extension" and value == table["__has_feature", name]:
                continue  # The extension lookup falls through to the feature lookup.
            if value != int(op == "__is_identifier"):
                supported[op, name, value].add(mode)

    labels = {
        frozenset(modes): "both",
        frozenset(modes[:2]): "c",
        frozenset(modes[2:]): "cpp",
        frozenset(modes[4:]): "cpp20",
        frozenset(modes[::2]): "gnu",
        frozenset(modes) - {"c17"}: "gnu_or_cpp",
    }
    tables = defaultdict(set)
    for (op, name, value), available in supported.items():
        tables[op, labels[frozenset(available)], value].add(name)
    return tables


def block(label, lines):
    assert all('"""' not in line and "$" not in line and "\\" not in line for line in lines)
    return f'priv const prof_{label}: str = """\n' + "\n".join(lines) + '\n"""\n'


def grouped_keys(names):
    # Delimit both ends so a substring never counts as a supported spelling.
    lines = []
    row = "|"
    for name in sorted(names):
        assert "|" not in name
        if len(row) + len(name) > 108:
            lines.append(row)
            row = "|"
        row += name + "|"
    lines.append(row)
    return lines


def partition(profiles, key):
    # Store each spelling once, guarded by exactly the ABIs that support it.
    groups = defaultdict(set)
    for name in set.union(*(p[key] for p in profiles.values())):
        abis = tuple(abi for abi, p in profiles.items() if name in p[key])
        groups[abis].add(name)
    for abis, names in sorted(groups.items()):
        if len(abis) == len(TARGETS):
            yield "", "", names
        else:
            guard = " || ".join(f"abi is .{abi}" for abi in abis)
            yield "_" + "_".join(abis).lower(), f"({guard})", names


def generate():
    tables = []
    lookup = ["priv fn abi_target(abi: Abi) -> str {", "    match abi {"]
    for abi, flags in TARGETS.items():
        lookup.append(f'        .{abi} => "{flags[0]}",')
    lookup.extend(["    }", "}", ""])
    defs = {abi: def_tables(abi) for abi in TARGETS}
    for label in next(iter(defs.values())):
        groups = list(partition(defs, label))
        if len(groups) > 1:
            lookup.append(f"priv fn load_{label}(mut defs: Map<str, str>, abi: Abi) {{")
        for suffix, guard, rows in groups:
            tables.append(block(label + suffix, sorted(rows)))
            if len(groups) > 1:
                call = f"prof_load(mut defs, prof_{label}{suffix})"
                lookup.append(f"    if {guard} {{ {call} }}" if guard else f"    {call}")
        if len(groups) > 1:
            lookup.extend(["}", ""])
    lookup.append("priv fn prof_lookup(abi: Abi, op: str, key: str, cpp: bool, cpp20: bool, strict: bool) -> i64 {")
    guards = {
        "both": "",
        "c": "!cpp && ",
        "cpp": "cpp && ",
        "cpp20": "cpp && cpp20 && ",
        "gnu": "!strict && ",
        "gnu_or_cpp": "(!strict || cpp) && ",
    }
    queries = {abi: query_tables(abi) for abi in TARGETS}
    keys = sorted(set.union(*(set(q) for q in queries.values())))
    for op in sorted({group[0] for group in keys}):
        condition = f'op == "{op}"'
        if op == "__has_feature":
            condition += ' || op == "__has_extension"'
        lookup.append(f"    if {condition} {{")
        for kind, mode, value in keys:
            if kind != op:
                continue
            label = f"{op[2:]}_{mode}_{value}"
            for suffix, test, choices in partition(queries, (kind, mode, value)):
                guard = guards[mode] + (test + " && " if test else "")
                # Keep scans of the large builtin and diagnostic sets bounded.
                buckets = defaultdict(set)
                large = sum(map(len, choices)) > 8000
                for choice in choices:
                    buckets[(len(choice) + 2) // 4 if large else 0].add(choice)
                for index, names in sorted(buckets.items()):
                    name = label + suffix + (f"_len{index}" if large else "")
                    length = f"key.len() / 4 == {index} && " if large else ""
                    tables.append(block(name, grouped_keys(names)))
                    lookup.append(f"        if {guard}{length}prof_{name}.contains(key) {{ return {value} }}")
        if op != "__has_extension":
            lookup.append("        return " + str(int(op == "__is_identifier")))
        lookup.append("    }")
    lookup.extend(["    0", "}", ""])
    return "\n".join(["\n".join(lookup), *tables])


if __name__ == "__main__":
    assert "12285214" in subprocess.check_output([CLANG, "--version"], text=True)
    path = Path(__file__).parent / "src/profile.blood"
    prefix, marker, _ = path.read_text().partition(MARKER)
    assert marker
    path.write_text(prefix + marker + "\n" + generate())
