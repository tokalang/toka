#!/usr/bin/env python3
"""Check dyn interface replay, cache identity, tools and both evidence protocols."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
FIX = ROOT / "tests/semantics/dyn_replay"
DRIVER = ROOT / "tools/scripts/toka_build.py"
PROVIDER = (FIX / "provider.tk").read_text()
MAIN = (FIX / "main.tk").read_text()
CHECKS = []


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def digest(data):
    return hashlib.sha256(data).hexdigest()


def run(work, *argv, rc=0, library=ROOT / "lib"):
    env = {k: v for k, v in os.environ.items() if not k.startswith("TOKA_")}
    env.update(TOKA_LIB=str(library), TOKA_USE_LIB_CACHE="0", PYTHONDONTWRITEBYTECODE="1")
    proc = subprocess.run(argv, cwd=work, env=env, capture_output=True, timeout=150)
    CHECKS.append(dict(argv=list(map(str, argv)), exit=proc.returncode, cwd=str(work),
                       stdout=digest(proc.stdout), stderr=digest(proc.stderr)))
    require(proc.returncode == rc, f"{argv} expected {rc}, got {proc.returncode}\n"
            f"{proc.stderr.decode(errors='replace')[-1600:]}")
    return proc


def reject(work, command, source, code):
    for flags in (["--check-only"], ["-c", "--emit-interface"], ["--emit-llvm"]):
        result = run(work, *command, *flags, source, "-o", "bad.o", rc=1)
        require(code.encode() in result.stderr, result.stderr[:1300])
        require(not any((work / file).exists() for file in ("bad.o", "bad.tki", "bad.ll")),
                "failed command emitted an artifact")


def versions(current, old):
    tools = [(current, ROOT / "lib", "0.22")]
    if old:
        tools.append((old, old.parents[2] / "lib", "0.21"))
    for producer, lib, version in tools:
        with tempfile.TemporaryDirectory() as tmp:
            work = Path(tmp).resolve()
            original = "pub fn answer() -> i32 { return 42 }\n"
            (work / "provider.tk").write_text(original)
            (work / "main.tk").write_text("import ./provider::{answer}\n"
                                           "fn main() -> i32 { return answer() - 42 }\n")
            run(work, producer, "-c", "--emit-interface", "provider.tk", "-o", "provider.o", library=lib)
            (work / "provider.tk").unlink()
            text = (work / "provider.tki").read_text()
            for field, value in (("compiler_version", version + ".0-1"), ("language_epoch", version),
                                 ("encap_epoch", "0.19"), ("format_version", "7")):
                require(f"// @meta {field}: {value}\n" in text, (version, field))
            for consumer, consumer_lib, target in tools:
                if target == version:
                    run(work, consumer, "main.tk", "provider.o", "-o", "run.exe", library=consumer_lib)
                    run(work, work / "run.exe")
                else:
                    failed = run(work, consumer, "-c", "main.tk", "-o", "bad.o",
                                 rc=1, library=consumer_lib)
                    require(b"E0901" in failed.stderr and b"Compiler version mismatch" in failed.stderr
                            and not (work / "bad.o").exists(), failed.stderr)
                    (work / "provider.tk").write_text(original)
                    graph = json.loads(run(work, consumer, "-c", "--dump-dependencies=json",
                                           "main.tk", library=consumer_lib).stdout)
                    provider = graph["modules"][str(work / "provider.tk")]
                    require(provider["kind"] == "source" and provider["fallback_triggered"], provider)
                    (work / "provider.tk").unlink()
                print("PASS versions", version, target, flush=True)


def cache(tokac):
    with tempfile.TemporaryDirectory() as tmp:
        work = Path(tmp).resolve()
        source = work / "provider.tk"
        main = MAIN.replace("dep/api", "./provider")
        (work / "main.tk").write_text(main)
        source.write_text(PROVIDER)
        command = [sys.executable, DRIVER, "--tokac", tokac, "--compiler-args=-I . -o run.exe", "main.tk"]
        def plan():
            return json.loads(run(work, *command, "--plan").stdout)
        def rebuild(result):
            run(work, *command, "--build")
            run(work, work / "run.exe", rc=result)
            require(plan()["status"] == "clean", "warm rebuild unexpectedly dirty")
        require(plan()["status"] == "dirty", "cold cache reported clean")
        rebuild(0)
        manifest = work / ".toka/build/manifest.json"
        graph = json.loads(manifest.read_text())
        module = graph["modules"][str(source)]
        interface = Path(module["outputs"]["interface"])
        before = interface.read_bytes()
        for key in ("language_epoch", "compiler_version", "shadow_coordinate", "local_body_policy"):
            saved = module[key]
            module[key] = "stale"
            manifest.write_text(json.dumps(graph))
            require(str(work / "main.tk") in plan()["dirty_roots"], key)
            module[key] = saved
        manifest.write_text(json.dumps(graph))
        interface.write_bytes(before.replace(b"0.22.0-1", b"0.21.0-1"))
        require(plan()["status"] == "dirty", "accepted changed interface output")
        interface.write_bytes(before)
        for changed in (PROVIDER.replace("Item=i32", "Item=u32"),
                        PROVIDER.replace("fn get(self)", "fn get(self#)"),
                        PROVIDER.replace("    pub fn get(self) -> Item\n", "").replace(
                            "    pub fn code", "    pub fn get(self) -> Item\n    pub fn code")):
            source.write_text(changed)
            require(str(work / "main.tk") in plan()["dirty_roots"], "reused stale signature or slot")
        source.write_text(PROVIDER.replace("return helper()", "return helper() + 1"))
        require(str(work / "main.tk") in plan()["dirty_roots"], "default body edit ignored")
        rebuild(1)
        def surface(blob):
            return re.search(rb"// @meta replay_surface_hash: (\w+)", blob).group(1)
        require(surface(before) != surface(interface.read_bytes()), "default not covered by replay hash")
        print("PASS cold, warm and changed inputs", flush=True)


def rehash_interface(text):
    # Exercise body validation independently of the transport checksum.
    declarations = text.split("\n\n", 1)[1]
    prefix = "// @local_body_policy checked-local-v2\n// @language_epoch 0.22\n// @encap_epoch 0.19\n"
    value = 14695981039346656037
    for byte in (prefix + declarations).encode():
        value = ((value ^ byte) * 1099511628211) & 0xffffffffffffffff
    return re.sub(r"replay_surface_hash: [0-9a-f]+", f"replay_surface_hash: {value:016x}", text)


def package(work, tokac):
    pkg = work / "pkg"
    pkg.mkdir()
    for name in ("provider.tk", "api.tk"):
        shutil.copyfile(FIX / name, pkg / name)
    (work / "main.tk").write_text(MAIN)
    return [tokac, "--pkg", f"dep={pkg}", "--pkg-node", "dep=sample",
            "--workspace-node", "app", "--workspace-root", work]


def decisions(document, work):
    data = json.loads(document)
    require(data["schema"] == "toka.semantic-evidence" and data["version"] == 2, "wrong protocol")
    records = [r for r in data["records"] if r["rule"] == "DYN-DISPATCH-001"
               and (work / r["primary_location"]["file"]).resolve() == work / "main.tk"]
    for record in records:
        if record["operation"] in ("DynCall", "DynForward"):
            require(not ({"owner", "targets"} & set(record["dyn"])), "invented runtime target")
    return records


def package_visibility(tokac):
    with tempfile.TemporaryDirectory() as tmp:
        work = Path(tmp).resolve()
        command = package(work, tokac)
        facet = work / "pkg/facet.tk"
        facet.write_text("pub trait @Access {\n    type Item\n"
                         "    pkg fn package_only(self) -> Item\n}\n")
        (work / "main.tk").write_text(
            "import dep/facet::{@Access as View}\n"
            "fn read(v: dyn @View<Item=i32>) -> i32 { return v.package_only() }\n"
            "fn main() -> i32 { return 0 }\n")
        reject(work, command, "main.tk", "E0437")
        run(work, *command, "-c", "--emit-interface", facet, "-o", facet.with_suffix(".o"))
        facet.unlink()
        reject(work, command, "main.tk", "E0437")
        print("PASS cross-package method visibility with and without source", flush=True)


def replay(tokac):
    for opt in ("-O0", "-O2"):
        with tempfile.TemporaryDirectory() as tmp:
            work = Path(tmp).resolve()
            command = package(work, tokac) + [opt]
            pkg = work / "pkg"
            def execute(objects):
                result = run(work, *command, "--semantic-evidence=v2", "main.tk", *objects,
                             "-o", "run.exe")
                require(b"W0402" not in result.stderr, result.stderr)
                run(work, work / "run.exe")
                records = decisions(result.stdout, work)
                targets = [r["dyn"]["targets"] for r in records if r["operation"] == "DynErasure"]
                require({tuple(m["default"] for m in entries) for entries in targets} ==
                        {(False, True, True), (False, True, False)}, "lost default or override")
                # The declaration offsets belong to different physical files.
                for record in records:
                    for binding in record["dyn"]["bindings"]:
                        binding.pop("name_location")
                        binding.pop("type_location")
                return [(r["operation"], r["subject"], r["decision"], r["primary_location"], r["dyn"])
                        for r in records]
            source = execute([])
            for name in ("provider", "api"):
                run(work, *command, "-c", "--emit-interface", pkg / (name + ".tk"),
                    "-o", pkg / (name + ".o"))
                (pkg / (name + ".tk")).unlink()
            interface = pkg / "provider.tki"
            text = interface.read_text()
            require("local_body_definitions: f/0,t/1/1,t/1/2" in text and "Self: @Base" in text and
                    "return helper()" in text and "return self.get()" in text, "missing default material")
            hidden = execute(["pkg/provider.o", "pkg/api.o"])
            require(source == hidden, "caller decisions changed after hiding sources")
            if opt == "-O0":
                index = json.loads(run(work, *command, "--semantic-index=json", "main.tk").stdout)
                symbols = {item["id"]: item for item in index["symbols"]}
                calls = [symbols[ref["symbol"]] for ref in index["occurrences"]
                         if ref["role"] == "call" and ref["location"]["file"] == str(work / "main.tk")
                         and symbols[ref["symbol"]]["name"] == "value"]
                require(len(calls) == 1, "missing interface method reference")
                target = calls[0]["declaration"]
                pos = target["range"]["start"]
                require(target["file"] == str(interface) and
                        text.splitlines()[pos["line"]][pos["character"]:].startswith("value"),
                        "interface navigation must use the file that supplied the tokens")
                for edit in (text.replace(",t/1/2", ""), text.replace("t/1/2", "t/1/0"),
                             text.replace("t/1/2", "t/1/1"), text.replace("f/0,", ""),
                             text.replace("return 7", "return 8"), text.replace("Self: @Base", ""),
                             text.replace("language_epoch: 0.22", "language_epoch: 0.21")):
                    require(edit != text, "ineffective negative control")
                    interface.write_text(edit)
                    reject(work, command, "main.tk", "E0901")
                trimmed = text.replace("f/0,", "").replace(" {\n  return 7\n}", "")
                require("return 7" not in trimmed, "helper definition still present")
                interface.write_text(rehash_interface(trimmed))
                reject(work, command, "main.tk", "E0406")
                interface.write_text(text)
                wrong_node = ["dep=other" if arg == "dep=sample" else arg for arg in command]
                reject(work, wrong_node, "main.tk", "E0901")
                (work / "main.tk").write_text(MAIN.replace("impl Other@Base {}", ""))
                reject(work, command, "main.tk", "E0608")
            print("PASS source, external package re-export and source-hidden execution", opt, flush=True)


def tools(tokac):
    with tempfile.TemporaryDirectory() as tmp:
        work = Path(tmp).resolve()
        command = package(work, tokac)
        fmt = tokac.with_name("tokafmt.exe" if os.name == "nt" else "tokafmt")
        source = work / "main.tk"
        def inspect():
            records = decisions(run(work, *command, "--check-only", "--semantic-evidence=v2",
                                    "main.tk").stdout, work)
            record = next(r for r in records if r["operation"] == "DynFormation")
            binding = record["dyn"]["bindings"][0]
            text = source.read_text().splitlines()
            for field, name in (("name_location", "Item"), ("type_location", "i32")):
                pos = binding[field]
                require(text[pos["line"]-1][pos["column"]-1:].startswith(name), field)
            index = json.loads(run(work, *command, "--semantic-index=json", "main.tk").stdout)
            symbols = {item["id"]: item for item in index["symbols"]}
            refs = {}
            for occurrence in index["occurrences"]:
                loc = occurrence["location"]
                if loc["file"] != str(source) or occurrence["declaration"]:
                    continue
                pos = loc["range"]["start"]
                target = symbols[occurrence["symbol"]]
                if target["declaration"]["file"] == str(work / "pkg/provider.tk"):
                    word = text[pos["line"]][pos["character"]:loc["range"]["end"]["character"]]
                    refs[word] = target["name"]
            for name, decl in (("Local", "Read"), ("Item", "Item"), ("value", "value")):
                require(refs.get(name) == decl, (name, refs))
            return record["dyn"]["schema"]
        before = inspect()
        formatted = run(work, fmt, source).stdout
        source.write_bytes(formatted)
        require(formatted == run(work, fmt, source).stdout and before == inspect(),
                "formatter changed the binding identity or was not idempotent")
        shutil.copyfile(FIX / "loan.tk", source)
        run(work, tokac, "-c", "--emit-interface", "main.tk", "-o", "main.o")
        plain = [(work / f).read_bytes() for f in ("main.o", "main.tki")]
        output = run(work, tokac, "-c", "--emit-interface", "--semantic-evidence=v2",
                     "main.tk", "-o", "main.o").stdout
        require(plain == [(work / f).read_bytes() for f in ("main.o", "main.tki")],
                "evidence changed generated output")
        require(output == run(work, tokac, "-c", "--emit-interface", "--semantic-evidence=v2",
                              "main.tk", "-o", "main.o").stdout, "nondeterministic evidence")
        calls = {r["subject"]: r["dyn"] for r in decisions(output, work) if r["operation"] == "DynCall"}
        require(calls["add"]["permission"] == "exclusive" and calls["add"]["source"] == "r"
                and calls["add"]["arguments"][0]["transfer"] == "consume"
                and calls["view"]["dependencies"] == [{"member": "", "source": "self"}],
                "incomplete method decision")
        scoped = json.loads(run(work, tokac.with_name("toka.exe" if os.name == "nt" else "toka"),
                                "evidence", "--version", "2", "--json", "main.tk").stdout)
        require(scoped["version"] == 2 and any(r.get("dyn") for r in scoped["records"]), "SDK v2")
        legacy = json.loads(run(work, tokac, "--semantic-evidence=json", "--check-only", "main.tk").stdout)
        require(legacy["version"] == 1 and not any("dyn" in r for r in legacy["records"]), "v1 changed")
        source.write_text(source.read_text().replace("r#.add", "r.add"))
        failed = run(work, tokac, "--semantic-evidence=v2", "--check-only", "main.tk", rc=1)
        require(any(r["decision"] == "Reject" and r["dyn"]["diagnostic"] == "E0443"
                    and r["primary_location"]["line"] > 0 for r in decisions(failed.stdout, work)),
                "missing rejection and location")
        print("PASS navigation, formatter and evidence v1/v2", flush=True)


def rejection_evidence(tokac):
    from test_dyn_trait_semantics import MAIN as entry, READ, cases

    programs = {name: (source, code) for name, source, code in cases()}
    client = READ + """shape Client()
impl Client {
    pub fn accept(self, _r: dyn @Read<Item=u8>) {}
}
"""
    value = "fn f(c: Client, x: Reader) { c.accept(x) }" + entry
    programs["member"] = (client + value, "E04510")
    programs["member positive"] = (client.replace("Item=u8", "Item=i32") + value, "")
    programs["member forward"] = (client + "fn f(c: Client, x: View) { c.accept(x) }" + entry,
                                  "E04510")
    programs["sibling"] = (READ + "fn use(v: View, _ok: bool) -> i32 { return v.size() }\n"
                          "fn f(x: Reader) -> i32 { return use(x, 1) }" + entry, "E04571")
    controls = {
        "member": "DynErasure", "member forward": "DynForward",
        "read-only source": "DynErasure", "no upgrade": "DynForward",
        "binding mismatch": "DynForward", "bound return": "DynFormation",
        "unexpected marker": "DynErasure", "existing loan": "DynErasure",
        "field": "DynFormation", "alias chain": "DynFormation",
        "inferred array": "DynFormation", "unknown trait": "DynFormation",
        "projection unbound alias": "DynFormation",
        "wrong result": None, "sibling": None, "member positive": None,
    }
    with tempfile.TemporaryDirectory() as tmp:
        work = Path(tmp).resolve()
        for name, operation in controls.items():
            source, code = programs[name]
            (work / "main.tk").write_text(source)
            def check(*flags):
                return run(work, tokac, "--check-only", *flags, "main.tk", rc=int(bool(code)))
            plain = check()
            legacy = check("--semantic-evidence=json")
            current = check("--semantic-evidence=v2")
            require(plain.stderr == legacy.stderr == current.stderr and
                    (not code or code.encode() in current.stderr), f"{name}: diagnostics changed")
            require(not any("dyn" in r for r in json.loads(legacy.stdout)["records"]), "v1 changed")
            records = decisions(current.stdout, work)
            rejected = [r for r in records if r["decision"] == "Reject"]
            if not operation:
                expected = "DynCall" if name == "wrong result" else "DynErasure"
                require(not rejected and any(r["operation"] == expected and r["decision"] == "Allow"
                                             for r in records), f"{name}: unrelated rejection")
                continue
            require(len(rejected) == 1, (name, rejected))
            failure = rejected[0]
            facts = failure["dyn"]
            loc = failure["primary_location"]
            require(failure["operation"] == operation and facts["diagnostic"] == code and
                    f":{loc['line']}:{loc['column']}".encode() in plain.stderr and
                    not ({"owner", "targets"} & set(facts)), f"{name}: incorrect rejection facts")
            if operation != "DynFormation":
                require(facts["source"] == "x" and facts["source_location"]["line"] > 0,
                        f"{name}: missing argument source")
            if name == "bound return":
                require(not any(r["decision"] == "Allow" for r in records), "return was admitted")
    print("PASS scoped dyn rejections and unchanged diagnostics", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", required=True, type=Path)
    parser.add_argument("--previous-tokac", type=Path, help="compiler in a 0.21 source build")
    parser.add_argument("--output-receipt", type=Path)
    parser.add_argument("--suite", choices=["all", "versions", "cache", "replay", "tools", "rejections"], default="all")
    args = parser.parse_args()
    bin_dir = args.build_dir.resolve() / "bin"
    tokac = bin_dir / ("tokac.exe" if os.name == "nt" else "tokac")
    previous = args.previous_tokac.resolve() if args.previous_tokac else None
    if args.suite in ("all", "versions"):
        versions(tokac, previous)
    if args.suite in ("all", "cache"):
        cache(tokac)
    if args.suite in ("all", "replay"):
        package_visibility(tokac)
        replay(tokac)
    if args.suite in ("all", "tools"):
        tools(tokac)
    if args.suite in ("all", "rejections"):
        rejection_evidence(tokac)
    if args.output_receipt:
        data = dict(compiler=digest(tokac.read_bytes()), checks=CHECKS)
        if previous:
            data["previous"] = digest(previous.read_bytes())
        args.output_receipt.write_text(json.dumps(data, indent=2) + "\n")


if __name__ == "__main__":
    main()
