#!/usr/bin/env python3
"""Replay the 0.21.0 dyn observations, including known failures, on demand."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import shutil
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[2]
TESTS = ROOT / "tests"
FIXTURES = TESTS / "semantics/dyn_baseline"
INTERFACE = {
    "compiler_version": "0.21.0-1", "format_version": "7",
    "language_epoch": "0.21", "encap_epoch": "0.19",
}
READER = """trait @Read {{
    pub fn read(self#) -> i32
}}

shape Reader(value: i32)
impl Reader@Read {{
    pub fn read(self#) -> i32 {{ return self.value }}
}}

fn invoke({param}: {kind}) -> i32 {{
    return {receiver}.read()
}}

fn main() -> i32 {{ return 0 }}
"""


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def sha256(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def run(case, cwd, *args, rc=0):
    argv = list(map(str, args))
    env = {k: v for k, v in os.environ.items() if not k.startswith("TOKA_")}
    env.update(TOKA_LIB=str(ROOT / "lib"), TOKA_USE_LIB_CACHE="0")
    result = subprocess.run(argv, cwd=cwd, env=env, text=True,
                            capture_output=True, timeout=90)
    case.setdefault("commands", []).append({
        "argv": argv, "cwd": str(cwd), "exit": result.returncode,
        "stdout": result.stdout, "stderr": result.stderr,
    })
    require(result.returncode == rc, f"{argv} expected {rc}, got "
            f"{result.returncode}\n{result.stderr}\n{result.stdout[:1500]}")
    return result


def semantic_cases():
    fail = TESTS / "fail"
    binding = ["E0463", "E0617"]
    yield "B1-complete", fail / "dyn_trait_associated_type_binding_syntax.tk", binding
    yield "B1-missing", fail / "dyn_trait_associated_type.tk", ["E0617"]
    yield "B1-call", FIXTURES / "bound_call.tk", binding + ["E0617", "E04571"]
    yield "bound-return", FIXTURES / "bound_return.tk", binding

    # Keep the declaration and method constant. Vary only the view and use.
    for view, kind, param, unmarked, marked in (
        ("direct", "Reader", "r#", ["E0443"], []),
        ("shared", "dyn @Read", "r", [], []),
        ("exclusive", "dyn @Read", "r#", ["E0417"], ["E0417"]),
    ):
        for marker, errors in (("", unmarked), ("#", marked)):
            source = READER.format(param=param, kind=kind, receiver="r" + marker)
            yield f"B2-{view}-{'marked' if marker else 'bare'}", source, errors

    yield "B3-receiver", FIXTURES / "cede_receiver.tk", []
    yield "B3-argument", FIXTURES / "cede_argument.tk", []
    rollback = TESTS / "semantics/stage1_dynamic_trait_cede"
    yield "rollback", rollback / "rejected_expression_receiver_restores_source.tk", ["E04509"]
    for name in ("alias_associated_type", "field_associated_type", "async_alias",
                 "async_param", "async_cast", "generic_trait", "generic_method",
                 "cast_self_return", "self_return", "async_return"):
        yield name, fail / f"dyn_trait_{name}.tk", ["E0617"] * (2 if name == "async_return" else 1)
    yield "privacy", fail / "dyn_privacy.tk", ["E0437"]
    yield "private-method", fail / "dyn_trait_cross_module_private_method.tk", ["E0437"]
    yield "trait-set", fail / "dyn_trait_set_object.tk", ["E01245"]
    for name in ("g06_dyn_trait_proposal", "g08_empty_marker_dyn_vtable",
                 "g08_trusted_generic_dyn_vtable"):
        yield name, TESTS / "pass" / f"{name}.tk", []


def check_semantics(case, cwd, tokac, name, source, errors):
    if isinstance(source, str):
        case["source"] = source
        source = cwd / "main.tk"
        source.write_text(case["source"], encoding="utf-8")
    case.update(input_sha256=sha256(source), expected_errors=errors)
    modes = [("--check-only",)]
    if errors:
        modes.extend([("-c", "-o", "result.o"), ("--emit-llvm", "-o", "result.ll")])
    for mode in modes:
        result = run(case, cwd, tokac, *mode, "--diagnostics-json",
                     "-I", ROOT, source, rc=int(bool(errors)))
        doc = json.loads(result.stdout)
        diagnostics = [d for d in doc["diagnostics"] if d["severity"] == "error"]
        actual = [d["code"] for d in diagnostics]
        # The next statement can also refer to the rejected binding.
        # Record that cascade without requiring it for rollback correctness.
        if name == "rollback" and actual == ["E04509", "E0402"]:
            actual = actual[:1]
        require(doc["compiler_version"] == INTERFACE["compiler_version"] and
                doc["success"] == (not errors) and actual == errors,
                f"{name} {mode}: expected {errors}, got {actual}")
        if "E0463" in errors:
            require("Item=i32" in diagnostics[0]["message"], f"{name}: wrong undefined type")
        if name == "rollback":
            start = diagnostics[0]["primary"]["range"]["start"]
            line = source.read_text(encoding="utf-8").splitlines()[start["line"]]
            require("forward(cede source).take(amount)" in line and
                    line[start["character"]:].startswith("amount"), "wrong rollback site")
        require(not any(p.suffix in (".tki", ".o", ".ll") for p in cwd.iterdir()),
                f"{name} {mode}: unexpected artifact")
    if name == "B3-argument" or source.parent == TESTS / "pass":
        for opt in ("-O0", "-O2"):
            output = cwd / ("invoke" + opt)
            run(case, cwd, tokac, opt, "-I", ROOT, source, "-o", output)
            run(case, cwd, output)


def replay_link(case, cwd, tokac, probe, opt, hidden):
    if probe == "B4":
        provider = TESTS / "import_test/dyn_visibility_lib.tk"
        consumer = (TESTS / "pass/dyn_trait_cross_module_visibility.tk").read_text(
            encoding="utf-8").replace("tests/import_test/dyn_visibility_lib", "provider")
    else:
        provider = FIXTURES / "sample_provider.tk"
        consumer = (FIXTURES / "sample_consumer.tk").read_text(encoding="utf-8")
    (cwd / "consumer.tk").write_text(consumer, encoding="utf-8")
    case.update(provider_sha256=sha256(provider), consumer_sha256=sha256(cwd / "consumer.tk"))
    imports = cwd / "imports"
    imports.mkdir()
    args = [tokac, opt, "-I", "imports"]
    objects = []
    if hidden:
        # Even the absolute source_path in the TKI must stop resolving.
        with tempfile.TemporaryDirectory(dir=cwd) as directory:
            build = Path(directory)
            shutil.copyfile(provider, build / "provider.tk")
            run(case, build, tokac, opt, "-c", "--emit-interface",
                "provider.tk", "-o", "provider.o")
            for filename in ("provider.o", "provider.tki"):
                shutil.copyfile(build / filename, imports / filename)
        tki = (imports / "provider.tki").read_text(encoding="utf-8")
        meta = dict(re.findall(r"^// @meta (\w+): (.+)$", tki, re.MULTILINE))
        case["interface"] = meta
        require(INTERFACE.items() <= meta.items() and meta.get("target_triple") and
                not Path(meta["source_path"]).exists(), f"bad replay context: {meta}")
        if probe == "B5":
            require(meta.get("local_body_policy") == "checked-local-v2",
                    "unexpected generic body policy")
        objects.append("imports/provider.o")
        run(case, cwd, *args, "-c", "consumer.tk", "-o", "consumer.o")
        defined = run(case, cwd, "nm", objects[0]).stdout
        used = run(case, cwd, "nm", "consumer.o").stdout
        case["artifacts"] = {p.name: sha256(p) for p in (*imports.iterdir(), cwd / "consumer.o")}
    else:
        shutil.copyfile(provider, imports / "provider.tk")

    missing = (probe == "B4" and hidden and opt == "-O2" and
               platform.system() == "Darwin" and platform.machine() == "arm64")
    link = run(case, cwd, *args, "consumer.tk", *objects, "-o", "consumer", rc=int(missing))
    if probe == "B4" and hidden:
        refs = re.findall(r"\bU\s+(\S*VTable_\S+_VisibleShape)$", used, re.MULTILINE)
        require(len(refs) == 1, "expected one external VisibleShape table reference")
        symbol = refs[0]
        case["vtable"] = symbol
        if missing:
            failures = re.findall(r"error: (.+)", link.stderr)
            require(symbol not in defined and
                    failures == [f"undefined symbol: {symbol}", "LLD failed"] and
                    not (cwd / "consumer").exists(), f"unexpected link failure: {link.stderr}")
            return "known missing vtable"
        require(re.search(rf"\b[SDRVW]\s+{re.escape(symbol)}$", defined, re.MULTILINE),
                "missing provider definition")
    run(case, cwd, cwd / "consumer")
    return "ran successfully"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", required=True, type=Path)
    parser.add_argument("--output-receipt", required=True, type=Path)
    args = parser.parse_args()
    tokac = args.build_dir.resolve() / "bin/tokac"
    report = {
        "platform": platform.platform(), "machine": platform.machine(),
        "checkout": subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=ROOT,
                                            text=True).strip(),
        "compiler_sha256": sha256(tokac), "library": str(ROOT / "lib"),
        "runner_sha256": sha256(Path(__file__)),
        "cases": {}, "passed": False,
    }
    try:
        version = run(report, ROOT, tokac, "--version").stdout
        require("toka version 0.21.0 " in version, "requires the 0.21.0 compiler")
        for name, source, errors in semantic_cases():
            with tempfile.TemporaryDirectory(prefix="dyn-check-") as directory:
                case = report["cases"][name] = {}
                check_semantics(case, Path(directory), tokac, name, source, errors)
                print(name, " ".join(errors) or "accepted", flush=True)
        for probe in ("B4", "B5"):
            for opt in ("-O0", "-O2"):
                for hidden in (False, True):
                    name = f"{probe}{opt}-{'tki' if hidden else 'source'}"
                    with tempfile.TemporaryDirectory(prefix="dyn-link-") as directory:
                        case = report["cases"][name] = {}
                        case["outcome"] = replay_link(case, Path(directory), tokac,
                                                      probe, opt, hidden)
                        print(name, case["outcome"], flush=True)
        report["passed"] = True
    finally:
        args.output_receipt.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
