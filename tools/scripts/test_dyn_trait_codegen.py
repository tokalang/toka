#!/usr/bin/env python3
"""Exercise borrowed dyn calls, LLVM slot and ABI contracts, and separate linking."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[2]
TESTS = ROOT / "tests"
FIXTURES = TESTS / "semantics/dyn_dispatch"
BASELINE = TESTS / "semantics/dyn_baseline"


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def tables(ir):
    result = {}
    for symbol, count, entries in re.findall(
            r"^@(_VTable_[0-9A-F]+_[0-9A-F]+) = .*?constant \[(\d+) x ptr\] (.*)$",
            ir, re.MULTILINE):
        methods = re.findall(r"ptr @([^,\] ]+)", entries)
        require(len(methods) == int(count) and "ptr null" not in entries, "missing method slot")
        result[symbol] = methods
    return result


def inspect(name, ir):
    found = tables(ir)
    if name == "core":
        require(len(found) == 2, "expected two concrete tables")
        schemas = {symbol.rsplit("_", 1)[0] for symbol in found}
        require(len(schemas) == 1, "same binding must share one layout")
        for methods in found.values():
            require([m.rsplit("_", 1)[1] for m in methods] == ["get", "add", "tag"],
                    "slot order must follow trait declarations")
        for function in ("run", "see", "bump", "main"):
            body = re.search(r"^define [^\n]*@" + function + r"\(.*?^}", ir,
                             re.MULTILINE | re.DOTALL)
            require(body, f"missing {function}")
            code = body.group()
            require(not re.search(r"\bcall\b.*@(malloc|calloc|realloc|free|.*_drop)\(", code),
                    "borrowing must not allocate or drop")
            if function != "main":
                require("dyn.pair" not in code, "incoming dyn pair was repacked")
        require("alloca { ptr, ptr }" in ir, "missing borrowed pair")
    elif name in ("scalar", "scalar_bound"):
        require(len(found) == 1, "repeated erasure must reuse one scalar table")
        slots = next(iter(found.values()))
        require(len(slots) == (3 if name == "scalar_bound" else 2) and
                slots[0].endswith("_out.dyn.scalar") and slots[-1].endswith("_add"),
                "only by-value receivers need scalar entries")
        require(re.search(r"define internal i32 @" + re.escape(slots[0]) +
                          r"\(ptr .*?\) \{\nentry:\n  %self = load i32, ptr .*?\n"
                          r"  %\w+ = call i32 @\w+_out\(i32 %self\)", ir),
                "entry must load the scalar for the unchanged direct method")
        require("define void @" + slots[-1] + "(ptr " in ir,
                "writable self must still receive the caller's address")
        if name == "scalar_bound":
            require(slots[1].endswith("_wide.dyn.scalar") and
                    re.search(r"call void @\w+_wide\(ptr sret\(%Wide\) .*?, i32 %self, i32 ", ir),
                    "scalar entry must preserve sret and trailing arguments")
    elif name in ("large", "abi"):
        if name == "abi":
            require(len(found) == 1, "binding order changed the table identity")
            require([m.rsplit("_", 1)[1] for m in next(iter(found.values()))] == ["next", "map"],
                    "the resource must have exactly the declared slots")
        require(re.search(r"call void %dyn.slot\w*\(ptr sret\(%Wide\).*?, ptr .*?, ptr ", ir),
                "indirect wide return needs sret, self and captured argument")
        require(re.search(r"call void @\w+_(?:echo|map)\(ptr sret\(%Wide\).*?, ptr .*?, ptr ", ir),
                "direct wide return ABI differs")
    elif name == "once":
        for fn in ("make", "next"):
            require(len(re.findall(r"call [^\n]*@" + fn + r"\(", ir)) == 1,
                    f"evaluated {fn} more than once")
    elif name == "visible":
        require(len(found) == 1, "expected one visible trait table")
        slots = next(iter(found.values()))
        require(len(slots) == 2 and slots[0].endswith("_public_id") and
                slots[1].endswith("_private_id"), "visibility must not remove slots")
    elif name == "default":
        require(len(found) == 2 and all(len(methods) == 2 for methods in found.values()),
                "generic owners or default slots collided")
    return found


def modules(name):
    if name == "abi":
        return [("provider", (FIXTURES / "abi/provider.tk").read_text())], (
            FIXTURES / "abi/main.tk").read_text()
    if name == "visible":
        provider = TESTS / "import_test/dyn_visibility_lib.tk"
        main = (TESTS / "pass/dyn_trait_cross_module_visibility.tk").read_text()
        return [("provider", provider.read_text())], main.replace(
            "tests/import_test/dyn_visibility_lib", "provider")
    if name == "generic":
        return [("provider", (BASELINE / "sample_provider.tk").read_text())], (
            BASELINE / "sample_consumer.tk").read_text()
    if name == "default":
        return [("provider", (FIXTURES / "provider.tk").read_text())], (
            FIXTURES / "consumer.tk").read_text()
    multi = FIXTURES / "multi"
    return [(unit, (multi / (unit + ".tk")).read_text())
            for unit in ("a", "b", "first", "second")], (multi / "main.tk").read_text()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path, required=True)
    parser.add_argument("--output-receipt", type=Path)
    args = parser.parse_args()
    tokac = args.build_dir.resolve() / "bin" / ("tokac.exe" if os.name == "nt" else "tokac")
    env = {k: v for k, v in os.environ.items() if not k.startswith("TOKA_")}
    env.update(TOKA_LIB=str(ROOT / "lib"), TOKA_USE_LIB_CACHE="0")
    checks = []

    def compile_in(directory, *flags):
        subprocess.run([tokac, opt, "-I", str(work), *flags], cwd=directory,
                       env=env, check=True, timeout=150)

    def run(name, mode, source, imports=()):
        (work / "main.tk").write_text(source, encoding="utf-8")
        objects = []
        layouts = {}
        for unit, text in imports:
            file = unit + ".tk"
            if mode == "source":
                (work / file).write_text(text, encoding="utf-8")
                continue
            with tempfile.TemporaryDirectory() as tmp:
                build = Path(tmp)
                (build / file).write_text(text, encoding="utf-8")
                compile_in(build, "-c", "--emit-interface", file, "-o", unit + ".o")
                if opt == "-O0":
                    compile_in(build, "--emit-llvm", file, "-o", "unit.ll")
                    layouts[unit] = tables((build / "unit.ll").read_text())
                for suffix in (".o", ".tki"):
                    shutil.copyfile(build / (unit + suffix), work / (unit + suffix))
                objects.append(unit + ".o")
            require(not (build / file).exists(), "provider source still available")
        compile_in(work, "--check-only", "main.tk")
        compile_in(work, "-c", "main.tk", "-o", "main.o")
        compile_in(work, "--emit-llvm", "main.tk", "-o", "main.ll")
        ir = (work / "main.ll").read_text()
        if opt == "-O0":
            layouts["main"] = inspect(name, ir)
            if mode == "hidden" and name == "multi":
                a, b = layouts["first"], layouts["second"]
                require(len(a) == 2 and len(b) == 1 and b.items() <= a.items(),
                        "separate consumers disagree about aliased declarations")
            if mode == "hidden" and name != "multi":
                require(not layouts["provider"] and layouts["main"], "table emitted in wrong module")
        binary = work / ("run.exe" if os.name == "nt" else "run")
        linked_interfaces = {p.name: hashlib.sha256(p.read_bytes()).hexdigest()
                             for p in work.glob("*.tki")}
        compile_in(work, "main.tk", *objects, "-o", str(binary))
        subprocess.run([binary], cwd=work, env=env, check=True, timeout=30)
        artifacts = {p.name: hashlib.sha256(p.read_bytes()).hexdigest() for p in work.iterdir()
                     if p.suffix in (".tk", ".tki", ".ll", ".o") or p == binary}
        if name == "default" and mode == "hidden" and opt == "-O0":
            # A consumer-only instantiation cannot use stale method material.
            interface = work / "provider.tki"
            text = interface.read_text(encoding="utf-8")
            require("return self.get()" in text, "missing checked generic default")
            interface.write_text(text.replace("return self.get()", ""), encoding="utf-8")
            rejected = subprocess.run([tokac, "-I", ".", "-c", "main.tk", "-o", "bad.o"],
                                      cwd=work, env=env, capture_output=True, timeout=90)
            require(rejected.returncode == 1 and b"E0901" in rejected.stderr and
                    not (work / "bad.o").exists(), "accepted a stale generic method body")
        require(all(artifacts.get(file) == digest for file, digest in linked_interfaces.items()),
                "receipt does not match the interfaces used for linking")
        checks.append(dict(name=name, mode=mode, optimization=opt, exit=0,
                           tables=layouts, artifacts=artifacts))
        print("PASS", name, mode, opt, flush=True)

    for opt in ("-O0", "-O2"):
        for name in ("core", "scalar", "scalar_bound", "large", "option", "once", "cleanup"):
            with tempfile.TemporaryDirectory() as tmp:
                work = Path(tmp)
                run(name, "local", (FIXTURES / (name + ".tk")).read_text())
        for name in ("abi", "visible", "generic", "default", "multi"):
            imports, source = modules(name)
            for mode in ("source", "hidden"):
                with tempfile.TemporaryDirectory() as tmp:
                    work = Path(tmp)
                    run(name, mode, source, imports)

    if args.output_receipt:
        data = dict(compiler_sha256=hashlib.sha256(tokac.read_bytes()).hexdigest(), checks=checks)
        args.output_receipt.write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
