#!/usr/bin/env python3
"""Exercise the standard 0.22 SDK in an empty workspace, without a checkout."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import shutil
import subprocess
import sys
import tempfile

import release_platform_policy as policy


SCRIPTS = Path(__file__).resolve().parent
NEGATIVE = {
    "missing": "fn bad(_v: dyn @Count) {}",
    "duplicate": "fn bad(_v: dyn @Count<Item=i32, Item=i32>) {}",
    "hole": "fn bad(_v: dyn @Count<Item=_>) {}",
    "permission": "fn bad(v: View) -> i32 { return v#.advance(1) }",
    "forward": "fn use(v#: View) -> i32 { return v#.advance(1) }\n"
               "fn bad(v: View) -> i32 { return use(v#) }",
    "return": "fn bad(v: View) -> View { return v }",
    "alias": "fn use(a#: View, b: View) -> i32 { return a#.advance(1) + b.value() }\n"
             "fn bad(x#: Meter<i32>) -> i32 { return use(x#, x) }",
    "raw": "fn use(v: View) -> i32 { return v.value() }\n"
           "fn bad(*x: Meter<i32>) -> i32 { return use(x) }",
    "ascription": "fn bad(v: View) -> i32 { return v.value():i32 }",
}


def require(ok, message):
    if not ok:
        raise RuntimeError(message)


def sha(data):
    return hashlib.sha256(data).hexdigest()


def file_hash(path):
    require(path.is_file() and not path.is_symlink() and path.stat().st_size, f"invalid input: {path}")
    return sha(path.read_bytes())


def fixture_digest():
    root = SCRIPTS / "r018_fixtures"
    digest = hashlib.sha256()
    for path, expected in sorted(json.loads((root / "manifest.json").read_text()).items()):
        require(file_hash(root / path) == expected, f"changed fixture: {path}")
        digest.update(path.encode())
        digest.update(expected.encode())
    return digest.hexdigest()


def check_evidence(data):
    require(data["schema"] == "toka.semantic-evidence-view" and data["version"] == 2 and
            data["result"] == "passed", "invalid SDK evidence")
    records = [row for row in data["records"] if row["rule"] == "DYN-DISPATCH-001"]
    require(records and all(row["decision"] == "Allow" for row in records), "failed dispatch")
    calls = {}
    for row in records:
        facts = row["dyn"]
        if row["operation"] in ("DynCall", "DynForward"):
            require(not ({"owner", "targets"} & set(facts)), "inferred a runtime target")
        if row["operation"] == "DynCall":
            calls[facts["method"]] = (facts["slot"], facts["permission"])
    require(calls == {"advance": (1, "exclusive"), "value": (0, "shared"),
                      "offset": (2, "shared")}, "wrong slot or authority")
    erasures = [row["dyn"] for row in records if row["operation"] == "DynErasure"]
    require(erasures and any(row["operation"] == "DynForward" for row in records),
            "missing erasure or forwarding")
    for erasure in erasures:
        require([slot["method"] for slot in erasure["targets"]] == ["value", "advance", "offset"] and
                [slot["slot"] for slot in erasure["targets"] if slot["default"]] == [2] and
                [item["name"] for item in erasure["bindings"]] == ["Item"],
                "wrong concrete method selection")
    return erasures[0]["targets"]


def check_documents(sdk, version):
    for doc in ("compatibility_0.22.md", "semantic_evidence_v2.md", f"release_notes_{version}.md"):
        file_hash(sdk / "docs" / doc)


def exercise(args, work):
    sdk = args.sdk.resolve()
    descriptor = json.loads((sdk / "sdk.json").read_text())
    target = {"Darwin": "macos", "Linux": "linux"}[platform.system()] + "-" + {
        "x86_64": "x64", "arm64": "arm64", "aarch64": "arm64"}[platform.machine().lower()]
    require(target == args.target == descriptor["target"], "wrong native target")
    require(descriptor["schema"] == "toka.sdk-identity" and type(descriptor["version"]) is int and
            descriptor["version"] == 1 and descriptor["version_label"] == args.version and
            descriptor["candidate_revision"] == args.revision and descriptor["source_dirty"] is False
            and descriptor["build_testing"] is False, "wrong SDK identity or build profile")
    manifest = policy.get_bundle_manifest()
    for script in ("release_platform_policy.py", "test_0_22_candidate.py",
                   "test_compositional_convergence.py", "test_019_stage2_visibility_sema.py"):
        require(file_hash(SCRIPTS / script) == manifest["modules"][script], f"changed control: {script}")
    fixtures = fixture_digest()
    require(fixtures == manifest["fixtures_digest_022"], "wrong fixture set")
    binary_hashes = {tool: file_hash(sdk / "bin" / tool) for tool in policy.TOOLS}
    for tool, digest in binary_hashes.items():
        require(descriptor["tools"][tool]["sha256"] == digest, f"wrong SDK binary: {tool}")
    example = sdk / "examples/dyn_dispatch"
    inputs = {n: file_hash(example / n) for n in ("main.tk", "provider.tk")}
    require(inputs == manifest["examples_022"], "wrong installed example")
    check_documents(sdk, args.version)
    for schema in ("semantic-evidence", "semantic-evidence-view"):
        path = sdk / "schemas" / f"toka.{schema}.v2.schema.json"
        require(json.loads(path.read_text())["properties"]["version"] == {"const": 2}, str(path))

    env = {k: v for k, v in os.environ.items() if not k.startswith("TOKA")}
    env.update(TOKA_LIB=str(sdk / "lib"), TOKA_USE_LIB_CACHE="0", TOKA_OFFLINE="1",
               PATH=str(sdk / "bin") + os.pathsep + env.get("PATH", ""), PYTHONDONTWRITEBYTECODE="1")
    rows = []
    interface = None
    targets = None
    for name, folder, argv, code in policy.commands_022(str(sdk), str(work), str(SCRIPTS), sys.executable):
        cwd = work / folder
        if not cwd.exists():
            cwd.mkdir(parents=True)
            for filename in inputs:
                shutil.copyfile(example / filename, cwd / filename)
        if folder == "negative":
            case = name.split("-")[0]
            text = ("import ./provider::{Meter, @Counter as Count}\n"
                    "alias View = dyn @Count<Item=i32>\n" + NEGATIVE[case] +
                    "\nfn main() -> i32 { return 0 }\n")
            (cwd / (case + ".tk")).write_text(text)
        if folder == "incompatible":
            (cwd / "provider.tk").unlink(missing_ok=True)
            original = (work / "O0/hidden/provider.tki").read_text()
            if name == "missing-surface":
                changed = re.sub(r"^// @meta replay_surface_hash: .*\n", "", original, flags=re.MULTILINE)
            elif name == "stale-epoch":
                changed = original.replace("language_epoch: 0.22", "language_epoch: 0.21", 1)
            else:
                changed = original.replace("t/0/2,", "", 1)
            require(changed != original, f"ineffective control: {name}")
            (cwd / "provider.tki").write_text(changed)
        row = dict(name=name, cwd=str(cwd), argv=argv)
        if folder.endswith("/hidden") and not name.endswith("-provider"):
            require(not (cwd / "provider.tk").exists(), "provider source remains")
            row.update(source_hidden=True, interface_sha256=file_hash(cwd / "provider.tki"),
                       provider_sha256=file_hash(cwd / "provider.o"))
        if name.endswith("-run"):
            row["input_sha256"] = file_hash(cwd / "app")
        previous = set(cwd.iterdir())
        p = subprocess.run(argv, cwd=cwd, env=env, capture_output=True, timeout=600)
        require(p.returncode == int(bool(code)), f"{name}: {p.returncode} {p.stderr[-1200:]!r}")
        row.update(exit_code=p.returncode, stdout_sha256=sha(p.stdout), stderr_sha256=sha(p.stderr),
                   diagnostic=code, artifacts_absent=bool(code))
        if code:
            require(set(cwd.iterdir()) == previous, f"{name}: unexpected artifact")
            if code == "E0901":
                text = p.stderr.decode()
                require("error[E0901]" in text, text)
            else:
                text = p.stdout.decode()
                errors = [d["code"] for d in json.loads(text)["diagnostics"] if d["severity"] == "error"]
                require(errors == [code], f"{name}: {errors}")
            row["diagnostic_text"] = text
        elif name.startswith("version-") or name in ("visibility", "convergence"):
            row["stdout"] = p.stdout.decode()
        elif name.startswith("format-"):
            require(p.stdout.strip(), "empty format result")
            (cwd / "main.tk").write_bytes(p.stdout)
        elif name == "evidence":
            targets = check_evidence(json.loads(p.stdout))
            row["stdout"] = p.stdout.decode()
        elif "-o" in argv:
            row["output_sha256"] = file_hash(cwd / argv[argv.index("-o") + 1])
        if name.endswith("-provider"):
            tki = cwd / "provider.tki"
            meta = dict(re.findall(r"^// @meta (\w+): (.+)$", tki.read_text(), re.MULTILINE))
            interface = {k: meta[k] for k in policy.INTERFACE_022}
            require(interface == policy.INTERFACE_022 and
                    Path(meta["source_path"]).resolve() == (cwd / "provider.tk").resolve(), "wrong TKI")
            row["interface_sha256"] = file_hash(tki)
            (cwd / "provider.tk").unlink()
        rows.append(row)
        print("PASS", name, flush=True)
    return dict(schema="toka.0.22-candidate-controls", version=1, result="pass",
                candidate_revision=args.revision, version_label=args.version, target=args.target,
                source_dirty=False, build_testing=False, tools=binary_hashes, sdk=str(sdk),
                scripts=str(SCRIPTS), python=sys.executable, work=str(work), interface=interface,
                fixtures_digest=fixtures, examples=inputs, control_script_sha256=file_hash(Path(__file__)),
                slots=[x["method"] for x in targets], default_slots=[x["slot"] for x in targets if x["default"]],
                receipts=rows)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sdk", type=Path, required=True)
    parser.add_argument("--revision", required=True)
    parser.add_argument("--version", required=True)
    parser.add_argument("--target", required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=args.output) as tmp:
        result = exercise(args, Path(tmp).resolve())
        errors = policy.candidate_022_receipt_errors(result, args.revision, args.version, args.target)
        require(not errors, errors)
        (args.output / "result.json").write_text(json.dumps(result, indent=2) + "\n")
        print(f"0.22 installed candidate: {len(result['receipts'])} checks passed")


if __name__ == "__main__":
    main()
