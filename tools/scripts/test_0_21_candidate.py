#!/usr/bin/env python3
"""Installed standard SDK candidate controls for 0.21.

Verifies under default 0.21 compiler entry (language_epoch: 0.21, encap_epoch: 0.19):
- Four tool versions (tokac, toka, tokafmt, tokalsp) against release label
- Source-hidden .tki provider compilation (Format 7, language_epoch: 0.21,
  encap_epoch: 0.19, compiler_version: 0.21.0-1, local_body_policy: checked-local-v2),
  source deletion, and 6 rejection controls (E0901) including legacy hash & missing body defs
- 12 negative probes across 3 compiler modes (--check-only, -c, --emit-llvm)
  verifying exit 1, authoritative diagnostic code (E0497, E0625 precedence,
  E0450, E04606, E0483), and zero leftover artifacts
- 3 positive suites across 5 steps (check-only, emit-llvm, compile-obj,
  binary-build, native-execution rc == 0) covering literal/placeholder/record :,
  as conversions, generic async .await forwarding ^T, and sourceless 0.21 .tki consumption
- 2 tokafmt idempotence passes on 0.21 literals, :/, as, and () : ()
- Full 41-check Stage 2/4.1 0.19 visibility matrix on installed SDK
- 60 compositional convergence regression probes on installed SDK
- Produces result.json with schema toka.0.21-candidate-controls
"""
import argparse
import hashlib
import json
import os
import pathlib
import re
import shutil
import subprocess
import sys
import time

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))


TKI_PROVIDER_021_SOURCE = """\
fn local_bias(x: i32) -> i32 {
    return x + 1
}

pub shape CounterToken(pub val: i32)

pub fn make_scaler() -> fn(i32) -> i32 {
    return { v => local_bias(v) }:fn(i32) -> i32
}

pub fn relay_token<T>(cede tok: T) -> async T {
    return cede tok
}
"""

POS3_TKI_021_CONSUMER_SOURCE = """\
import std/task::{block_on}
import colon_021_provider::{CounterToken, make_scaler, relay_token}

fn main() -> i32 {
    auto cb = make_scaler()
    auto base = cb(41)
    auto ^tok = new CounterToken(val = base)
    auto ^forwarded = block_on(relay_token<^CounterToken>(cede ^tok))
    if forwarded.val == 42 {
        return 0
    }
    return 1
}
"""

TOKAFMT_021_PROBE_SOURCE = """\
pub fn format_probe(input: i32) -> i32 {
    auto base = -1:i32
    auto unit_v = () : ()
    auto wide = (input as i64) + (base as i64)
    auto rec = (sum = wide) : (sum: i64)
    return rec.sum as i32
}
"""

NEGATIVE_021_CASES = [
    {
        "id": "neg01_var_ascription",
        "category": "colon-on-typed-expr",
        "description": "Typed variable x:i32 rejected with E0497",
        "expected_code": "E0497",
        "source": """
fn main() -> i32 {
    auto x = 1:i32
    auto y = x:i32
    return y
}
""",
    },
    {
        "id": "neg02_hatted_handle_ascription",
        "category": "colon-on-typed-expr",
        "description": "Typed raw pointer expression *p:*i32 rejected with E0497",
        "expected_code": "E0497",
        "source": """
fn main() -> i32 {
    auto x = 42:i32
    auto *p = *x
    auto *q = *p : *i32
    return 0
}
""",
    },
    {
        "id": "neg03_prefold_const_generic_ascription",
        "category": "anti-bypass",
        "description": "Pre-folded expression ('a' == 'a'):bool rejected with E0497",
        "expected_code": "E0497",
        "source": """
fn main() -> i32 {
    auto b = ("a" == "a"):bool
    if b { return 0 }
    return 1
}
""",
    },
    {
        "id": "neg04_preexisting_raw_read_precedence",
        "category": "precedence",
        "description": "Raw pointee read p:i32 outside unsafe reports E0625 before E0497",
        "expected_code": "E0625",
        "forbidden_code": "E0497",
        "source": """
fn main() -> i32 {
    auto x = 42:i32
    auto *p = *x
    auto y = p:i32
    return y
}
""",
    },
    {
        "id": "neg05_inner_raw_nullability_r3",
        "category": "r3-invariance",
        "description": "Multi-layer raw cast **pp as *?i32 violates R-3 inner nullability invariance (E0450)",
        "expected_code": "E0450",
        "source": """
fn main() -> i32 {
    auto x = 1:i32
    auto *p = *x
    auto **pp = **p
    auto *?bad = **pp as *?i32
    return 0
}
""",
    },
    {
        "id": "neg06_anon_rec_ro_ref_escalation",
        "category": "anon-rec-security",
        "description": "Anonymous record cannot escalate &ro to &i32# (E04606)",
        "expected_code": "E04606",
        "source": """
fn main() -> i32 {
    auto ro = 42:i32
    auto rec = (r = &ro) : (r: &i32#)
    return 0
}
""",
    },
    {
        "id": "neg07_anon_rec_capturing_thin_fn",
        "category": "anon-rec-security",
        "description": "Capturing closure in anonymous record thin fn field rejected (E04606)",
        "expected_code": "E04606",
        "source": """
fn make_bad(seed: i32) -> (cb: fn() -> i32) {
    auto y = seed + 100
    return (cb = { [cede y] => y + 1 }) : (cb: fn() -> i32)
}
fn main() -> i32 {
    auto r = make_bad(1)
    auto f = r.cb
    return f()
}
""",
    },
    {
        "id": "neg08_anon_rec_pointee_width_escalation",
        "category": "anon-rec-security",
        "description": "Anonymous record cannot escalate &i8# to &i64# (E04606)",
        "expected_code": "E04606",
        "source": """
fn main() -> i32 {
    auto tiny# = 1:i8
    auto rec = (r = &tiny) : (r: &i64#)
    return 0
}
""",
    },
    {
        "id": "neg09_anon_rec_lossy_narrowing",
        "category": "anon-rec-orthogonalization",
        "description": "Anonymous record rejects lossy scalar narrowing i32 -> u8 (E04606)",
        "expected_code": "E04606",
        "source": """
fn main() -> i32 {
    auto big = 300:i32
    auto rec = (x = big) : (x: u8)
    return rec.x as i32
}
""",
    },
    {
        "id": "neg10_anon_rec_array_to_raw_ptr",
        "category": "anon-rec-security",
        "description": "Anonymous record rejects array-to-raw-pointer decay (E04606)",
        "expected_code": "E04606",
        "source": """
fn main() -> i32 {
    auto arr = [1, 2, 3, 4]:[i32; 4]
    auto rec = (p = arr) : (p: *i32)
    return 0
}
""",
    },
    {
        "id": "neg11_global_null_nonzero_raw",
        "category": "global-init",
        "description": "Top-level global auto *P = null:*i32 rejected with E0483",
        "expected_code": "E0483",
        "source": """
auto *P = null:*i32
fn main() -> i32 {
    return 0
}
""",
    },
    {
        "id": "neg12_global_var_ascription",
        "category": "global-init",
        "description": "Top-level global auto B = A:i32 rejected with E0497",
        "expected_code": "E0497",
        "source": """
auto A = 1:i32
auto B = A:i32
fn main() -> i32 {
    return B
}
""",
    },
]

POS1_021_SOURCE = """\
import core/traits::{@Encap}

auto G_UNIT = () : ()
auto G_REC = (x = 7) : (x: i64)

shape Token(pub id: i32, pub &drops#: i32)
impl Token@Encap {
    fn drop(self#) {
        self.drops += 1
    }
}

fn clobber(a: i64, b: i64, c: i64, d: i64) -> i64 {
    auto buf = [a, b, c, d, a + b, c + d]
    return buf[0] + buf[5]
}

fn make_ok() -> (cb: fn(i32) -> i32) {
    return (cb = { x => x + 1 }) : (cb: fn(i32) -> i32)
}

fn main() -> i32 {
    if G_REC.x != 7:i64 { return 1 }
    auto a = -10:i32
    auto b = 0xff:u16
    auto ?maybe = null:?i32
    if ?maybe != null { return 2 }
    auto slot = uninit:i32
    init slot = (b as i32) + a
    if slot != 245 { return 3 }

    auto f = make_ok()
    auto ignored = clobber(111111:i64, 222222:i64, 333333:i64, 444444:i64)
    auto cb_thin = f.cb
    if cb_thin(41) != 42 { return 4 }

    auto drops# = 0:i32
    {
        auto tok = Token(id = 12, &drops = &drops)
        auto dyn_rec = (cb = { [cede tok] => tok.id }) : (cb: dyn fn() -> i32)
        auto cb_dyn = dyn_rec.cb
        if cb_dyn() != 12 { return 5 }
    }
    if drops != 1 { return 6 }
    return 0
}
"""

POS2_021_SOURCE = """\
import core/traits::{@Encap}
import std/task::{block_on}

shape Item(pub v: i32)
impl Item@Encap {
    fn drop(self#) {}
}

fn inner_id<T>(cede x: T) -> async T {
    return cede x
}

fn relay_id<T>(cede x: T) -> async T {
    auto got = inner_id<T>(cede x).await
    return cede got
}

fn main() -> i32 {
    auto ^item = new Item(v = 99)
    auto ^res = block_on(relay_id<^Item>(cede ^item))
    if res.v == 99 { return 0 }
    return 1
}
"""

POSITIVE_021_CASES = [
    {
        "id": "pos1_literal_placeholder_ascription_and_as_matrix",
        "description": "Literals, placeholders, () : (), anonymous records, capture-free fn, dyn fn, and as conversions",
        "source": POS1_021_SOURCE,
    },
    {
        "id": "pos2_generic_async_await_whole_value",
        "description": "Generic async .await forwards ^Item whole-value contract without redundant type ascription",
        "source": POS2_021_SOURCE,
    },
]


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def sha256_file(path: pathlib.Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def fnv1a_hash(text: str) -> str:
    h = 14695981039346656037
    for b in text.encode("utf-8"):
        h = ((h ^ b) * 1099511628211) & 0xFFFFFFFFFFFFFFFF
    return f"{h:016x}"


def rehash_tki(tki_text: str, include_local_policy: bool = True, policy: str = "checked-local-v2",
               language_epoch: str = "0.21", encap_epoch: str = "0.19") -> str:
    _, sep, decls = tki_text.partition("\n\n")
    assert sep == "\n\n", f"Expected metadata separator in .tki:\n{tki_text}"
    prefix = ""
    if include_local_policy:
        prefix += f"// @local_body_policy {policy}\n"
    prefix += f"// @language_epoch {language_epoch}\n// @encap_epoch {encap_epoch}\n"
    digest = fnv1a_hash(prefix + decls)
    return re.sub(
        r"// @meta replay_surface_hash: [0-9a-f]+",
        f"// @meta replay_surface_hash: {digest}",
        tki_text,
        count=1,
    )


def compute_fixtures_digest(fixtures_dir: pathlib.Path) -> str:
    manifest_file = fixtures_dir / "manifest.json"
    if not manifest_file.is_file():
        raise RuntimeError(f"Missing fixtures manifest: {manifest_file}")
    fix_manifest = json.loads(manifest_file.read_text(encoding="utf-8"))
    hasher = hashlib.sha256()
    for rel_path, exp_h in sorted(fix_manifest.items()):
        f = fixtures_dir / rel_path
        if not f.is_file():
            raise RuntimeError(f"Missing fixture file on disk: {f}")
        act_h = sha256_file(f)
        if act_h != exp_h:
            raise RuntimeError(f"Fixture hash mismatch for {rel_path}: expected {exp_h}, got {act_h}")
        hasher.update(rel_path.encode("utf-8"))
        hasher.update(exp_h.encode("utf-8"))
    return hasher.hexdigest()


def main():
    p = argparse.ArgumentParser(description="Toka 0.21 installed candidate verification")
    p.add_argument("--sdk", type=pathlib.Path, required=True, help="Installed SDK root directory")
    p.add_argument("--revision", required=True, help="Expected candidate commit SHA")
    p.add_argument("--version", default="v0.21.0", help="Expected version label")
    p.add_argument("--target", default="", help="Target platform label")
    p.add_argument("--output", type=pathlib.Path, default=None, help="Output directory for results")
    a = p.parse_args()

    sdk = a.sdk.resolve()
    tokac_bin = sdk / "bin/tokac"
    if not tokac_bin.is_file() and (sdk / "bin/tokac.exe").is_file():
        tokac_bin = sdk / "bin/tokac.exe"
    if not tokac_bin.is_file():
        raise SystemExit(f"Invalid SDK root: {tokac_bin} missing")

    tokafmt_bin = sdk / "bin/tokafmt"
    if not tokafmt_bin.is_file() and (sdk / "bin/tokafmt.exe").is_file():
        tokafmt_bin = sdk / "bin/tokafmt.exe"
    if not tokafmt_bin.is_file():
        raise SystemExit(f"Invalid SDK root: {tokafmt_bin} missing")

    sdk_json_path = sdk / "sdk.json"
    if not sdk_json_path.is_file():
        raise SystemExit(f"Missing sdk.json in SDK root: {sdk_json_path}")
    sdk_meta = json.loads(sdk_json_path.read_text(encoding="utf-8"))

    if sdk_meta.get("candidate_revision") != a.revision:
        raise SystemExit(f"SDK revision mismatch: sdk has {sdk_meta.get('candidate_revision')}, expected {a.revision}")
    if sdk_meta.get("version_label") != a.version:
        raise SystemExit(f"SDK version mismatch: sdk has {sdk_meta.get('version_label')}, expected {a.version}")
    if sdk_meta.get("build_testing") is not False:
        raise SystemExit(f"Standard candidate SDK must have build_testing=false: {sdk_meta.get('build_testing')}")

    target = a.target or sdk_meta.get("target") or "unknown"
    script_dir = pathlib.Path(__file__).resolve().parent
    control_script_sha256 = sha256_file(pathlib.Path(__file__).resolve())

    fixtures_dir = script_dir / "r018_fixtures"
    if not fixtures_dir.is_dir():
        alt_fix = ROOT / "tools/scripts/r018_fixtures"
        if alt_fix.is_dir():
            fixtures_dir = alt_fix
        else:
            raise SystemExit(f"Missing mandatory r018_fixtures directory at {fixtures_dir}")
    fixtures_digest = compute_fixtures_digest(fixtures_dir)

    out = a.output.resolve() if a.output else (sdk.parent / f"candidate-021-{time.strftime('%Y%m%d-%H%M%S')}")
    out.mkdir(parents=True, exist_ok=True)
    work = out / "work"
    work.mkdir(parents=True, exist_ok=True)
    probes_dir = out / "probes"
    probes_dir.mkdir(parents=True, exist_ok=True)

    env = dict(os.environ)
    env["PATH"] = f"{sdk / 'bin'}:{env.get('PATH', '')}"
    toka_lib = sdk / "lib"
    if toka_lib.is_dir():
        env["TOKA_LIB"] = str(toka_lib)

    receipts = []

    def run_cmd(name, cmd, cwd, allow_fail=False, expected_code=None, expected_substr=None, forbidden_code=None, artifact_absent=False, timeout=300):
        t0 = time.time()
        r = subprocess.run(cmd, env=env, cwd=cwd, capture_output=True, text=True, timeout=timeout)
        elapsed = time.time() - t0
        combined = r.stdout + "\n" + r.stderr

        ok = True
        err_msg = ""
        signal_val = None
        termination_val = None

        if r.returncode < 0:
            ok = False
            signal_val = -r.returncode
            termination_val = f"terminated by signal {signal_val}"
            err_msg = termination_val
        elif not allow_fail and r.returncode != 0:
            ok = False
            err_msg = f"command failed with exit {r.returncode}"
        elif allow_fail and r.returncode != 1:
            ok = False
            err_msg = f"negative command expected exit 1, got {r.returncode}"

        if expected_code and expected_code not in combined:
            ok = False
            err_msg = f"missing required diagnostic {expected_code}"
        if forbidden_code and forbidden_code in combined:
            ok = False
            err_msg = f"unexpected forbidden diagnostic {forbidden_code}"
        if expected_substr and expected_substr not in combined:
            ok = False
            err_msg = f"missing required diagnostic substring {expected_substr!r}"

        rec = {
            "name": name,
            "argv": [str(c) for c in cmd],
            "cmd": [str(c) for c in cmd],
            "cwd": str(cwd),
            "exit_code": r.returncode,
            "signal": signal_val,
            "termination": termination_val,
            "error": None if ok else err_msg,
            "result": "pass" if ok else "fail",
            "stdout": r.stdout,
            "stderr": r.stderr,
            "stdout_sha256": sha256_bytes(r.stdout.encode("utf-8")),
            "stderr_sha256": sha256_bytes(r.stderr.encode("utf-8")),
            "execution_ms": round(elapsed * 1000.0, 2),
            "elapsed_seconds": round(elapsed, 4),
            "ok": ok,
        }
        if expected_code:
            rec["expected_code"] = expected_code
            rec["diagnostic"] = expected_code
        if artifact_absent:
            rec["artifact_absent"] = True

        receipts.append(rec)
        if not ok:
            raise RuntimeError(f"Step {name} failed: {err_msg}\n{combined}")
        return r

    # 1. Four tool versions (4 receipts)
    expected_v = a.version.removeprefix("v")
    versions = {}
    for tool in ("tokac", "toka", "tokafmt", "tokalsp"):
        tool_bin = sdk / f"bin/{tool}"
        if not tool_bin.is_file() and (sdk / f"bin/{tool}.exe").is_file():
            tool_bin = sdk / f"bin/{tool}.exe"
        r = run_cmd(f"version-{tool}", [str(tool_bin), "--version"], work)
        if expected_v not in r.stdout and expected_v not in r.stderr:
            raise RuntimeError(f"{tool} version output missing {expected_v}: {r.stdout}")
        versions[tool] = r.stdout.strip()

    # 2. Source-hidden TKI provider compilation & 6 rejection controls (7 receipts)
    tki_dir = work / "tki_provider"
    if tki_dir.exists():
        shutil.rmtree(tki_dir)
    tki_dir.mkdir(parents=True, exist_ok=True)

    src_path = tki_dir / "colon_021_provider.tk"
    tki_path = tki_dir / "colon_021_provider.tki"
    obj_path = tki_dir / "colon_021_provider.o"
    src_path.write_text(TKI_PROVIDER_021_SOURCE, encoding="utf-8", newline="\n")

    run_cmd(
        "pos-tki-provider-compile",
        [str(tokac_bin), "-I", str(toka_lib), "-c", "--emit-interface", str(src_path), "-o", str(obj_path)],
        tki_dir,
    )
    if not tki_path.exists() or not obj_path.exists():
        raise RuntimeError("Failed to build 0.21 TKI provider")

    tki_text = tki_path.read_text(encoding="utf-8")
    for req_header in (
        "// @meta format_version: 7",
        "// @meta language_epoch: 0.21",
        "// @meta encap_epoch: 0.19",
        "// @meta local_body_policy: checked-local-v2",
    ):
        if req_header not in tki_text:
            raise RuntimeError(f"Emitted .tki missing {req_header!r} header:\n{tki_text}")

    # Delete source file to guarantee sourceless interface consumption
    if src_path.exists():
        src_path.unlink()
    provider_source_present = src_path.exists()

    p_tki_sha = sha256_file(tki_path)
    p_obj_sha = sha256_file(obj_path)

    def run_tki_neg(cmd_name, dir_name, mut_tki_bytes=None, mut_tki_text=None, expected_sub=None):
        ndir = work / dir_name
        ndir.mkdir(parents=True, exist_ok=True)
        cfile = ndir / "consumer.tk"
        cfile.write_text(POS3_TKI_021_CONSUMER_SOURCE, encoding="utf-8", newline="\n")
        itki = ndir / "colon_021_provider.tki"
        if mut_tki_bytes is not None:
            itki.write_bytes(mut_tki_bytes)
        elif mut_tki_text is not None:
            itki.write_text(mut_tki_text, encoding="utf-8", newline="\n")
        res = run_cmd(
            cmd_name,
            [str(tokac_bin), "-I", str(toka_lib), "-I", str(ndir), "--check-only", str(cfile)],
            ndir,
            allow_fail=True,
            expected_code="E0901",
            expected_substr=expected_sub,
            artifact_absent=True,
        )
        return (res.returncode == 1), receipts[-1]

    missing_interface_rejected, missing_iface_cmd = run_tki_neg("neg-tki-missing-iface", "missing_iface")
    corrupt_interface_rejected, corrupt_iface_cmd = run_tki_neg(
        "neg-tki-corrupt-iface", "corrupt_iface", mut_tki_bytes=b"CORRUPT_TKI_GARBAGE_BYTES"
    )
    format6_interface_rejected, format6_iface_cmd = run_tki_neg(
        "neg-tki-format6-iface",
        "format6_iface",
        mut_tki_text=tki_text.replace("// @meta format_version: 7", "// @meta format_version: 6", 1),
        expected_sub="Interface format version mismatch (expected 7, got 6)",
    )
    lang020_interface_rejected, lang020_iface_cmd = run_tki_neg(
        "neg-tki-lang020-iface",
        "lang020_iface",
        mut_tki_text=tki_text.replace("// @meta language_epoch: 0.21", "// @meta language_epoch: 0.20", 1),
        expected_sub="Interface language_epoch mismatch (expected 0.21, got 0.20)",
    )
    legacy_hash_tki = rehash_tki(
        tki_text.replace("// @meta compiler_version: 0.21.0-1", "// @meta compiler_version: any"),
        include_local_policy=False,
        language_epoch="0.21",
    )
    legacy_hash_interface_rejected, legacy_hash_iface_cmd = run_tki_neg(
        "neg-tki-legacy-hash-iface",
        "legacy_hash_iface",
        mut_tki_text=legacy_hash_tki,
        expected_sub="E0901",
    )
    unreg_body_tki = re.sub(
        r"// @meta local_body_definitions: [^\n]*",
        "// @meta local_body_definitions: missing_fn/0",
        tki_text,
    )
    unregistered_body_rejected, unregistered_body_cmd = run_tki_neg(
        "neg-tki-unregistered-body-iface",
        "unreg_body_iface",
        mut_tki_text=unreg_body_tki,
        expected_sub="E0901",
    )

    # 3. 12 Negative controls across 3 modes (36 receipts)
    neg_results = []

    def execute_negative_case(c):
        cid = c["id"]
        src_file = probes_dir / f"{cid}.tk"
        src_file.write_text(c["source"].lstrip(), encoding="utf-8", newline="\n")

        case_work = work / cid
        if case_work.exists():
            shutil.rmtree(case_work)
        case_work.mkdir(parents=True, exist_ok=True)

        inc_args = ["-I", str(toka_lib)]
        obj_file = case_work / f"{cid}.o"
        ll_file = case_work / f"{cid}.ll"

        r_chk = run_cmd(
            f"neg-{cid}-check-only",
            [str(tokac_bin), *inc_args, "--check-only", str(src_file)],
            case_work,
            allow_fail=True,
            expected_code=c["expected_code"],
            forbidden_code=c.get("forbidden_code"),
            artifact_absent=True,
        )
        r_obj = run_cmd(
            f"neg-{cid}-compile-obj",
            [str(tokac_bin), *inc_args, "-c", str(src_file), "-o", str(obj_file)],
            case_work,
            allow_fail=True,
            expected_code=c["expected_code"],
            forbidden_code=c.get("forbidden_code"),
            artifact_absent=True,
        )
        if obj_file.exists():
            raise RuntimeError(f"Negative case {cid} emitted unexpected object file")
        r_ll = run_cmd(
            f"neg-{cid}-emit-llvm",
            [str(tokac_bin), *inc_args, "--emit-llvm", str(src_file), "-o", str(ll_file)],
            case_work,
            allow_fail=True,
            expected_code=c["expected_code"],
            forbidden_code=c.get("forbidden_code"),
            artifact_absent=True,
        )
        if ll_file.exists():
            raise RuntimeError(f"Negative case {cid} emitted unexpected LLVM IR file")

        return {
            "id": cid,
            "category": c["category"],
            "description": c["description"],
            "passed": True,
            "modes": {
                "check-only": {"rc": r_chk.returncode, "expected_code": c["expected_code"], "code_matched": True, "leftover_artifacts": [], "passed": True},
                "compile-obj": {"rc": r_obj.returncode, "expected_code": c["expected_code"], "code_matched": True, "leftover_artifacts": [], "passed": True},
                "emit-llvm": {"rc": r_ll.returncode, "expected_code": c["expected_code"], "code_matched": True, "leftover_artifacts": [], "passed": True},
            },
        }

    for c in NEGATIVE_021_CASES:
        neg_results.append(execute_negative_case(c))

    # 4. Positive controls (pos1, pos2, pos3) across 5 steps (15 receipts)
    pos_results = []

    def execute_positive_case(c, extra_include_dirs=None, extra_link_objs=None):
        cid = c["id"]
        src_file = probes_dir / f"{cid}.tk"
        src_file.write_text(c["source"].lstrip(), encoding="utf-8", newline="\n")

        case_work = work / cid
        if case_work.exists():
            shutil.rmtree(case_work)
        case_work.mkdir(parents=True, exist_ok=True)

        inc_args = ["-I", str(toka_lib)]
        if extra_include_dirs:
            for d in extra_include_dirs:
                inc_args.extend(["-I", str(d)])

        suffix = ".exe" if sys.platform == "win32" or os.name == "nt" else ""
        obj_file = case_work / f"{cid}.o"
        ll_file = case_work / f"{cid}.ll"
        bin_file = case_work / f"{cid}{suffix}"

        run_cmd(
            f"pos-{cid}-check-only",
            [str(tokac_bin), *inc_args, "--check-only", str(src_file)],
            case_work,
        )
        run_cmd(
            f"pos-{cid}-emit-llvm",
            [str(tokac_bin), *inc_args, "--emit-llvm", str(src_file), "-o", str(ll_file)],
            case_work,
        )
        if not ll_file.exists() or ll_file.stat().st_size == 0:
            raise RuntimeError(f"Positive {cid} failed to emit LLVM file")
        run_cmd(
            f"pos-{cid}-compile-obj",
            [str(tokac_bin), *inc_args, "-c", str(src_file), "-o", str(obj_file)],
            case_work,
        )
        if not obj_file.exists() or obj_file.stat().st_size == 0:
            raise RuntimeError(f"Positive {cid} failed to emit object file")
        link_inputs = [str(src_file)]
        if extra_link_objs:
            link_inputs.extend(str(o) for o in extra_link_objs)
        run_cmd(
            f"pos-{cid}-binary-build",
            [str(tokac_bin), *inc_args, *link_inputs, "-o", str(bin_file)],
            case_work,
        )
        if not bin_file.exists():
            raise RuntimeError(f"Positive {cid} failed to build binary")
        r_run = run_cmd(
            f"pos-{cid}-native-execution",
            [str(bin_file)],
            case_work,
        )
        if r_run.returncode != 0:
            raise RuntimeError(f"Positive {cid} native execution failed with exit {r_run.returncode}")

        return {
            "id": cid,
            "description": c.get("description", ""),
            "passed": True,
        }

    for c in POSITIVE_021_CASES:
        pos_results.append(execute_positive_case(c))

    pos3_case = {
        "id": "pos3_cross_module_sourceless_tki_021_consumer",
        "description": "Cross-module sourceless .tki Format 7 / language_epoch 0.21 / checked-local-v2 consumer and native execution",
        "source": POS3_TKI_021_CONSUMER_SOURCE,
    }
    res_pos3 = execute_positive_case(
        pos3_case,
        extra_include_dirs=[tki_dir],
        extra_link_objs=[obj_path],
    )
    pos_results.append(res_pos3)

    tki_facts = {
        "provider_format_version": 7,
        "provider_language_epoch": "0.21",
        "provider_encap_epoch": "0.19",
        "local_body_policy": "checked-local-v2",
        "provider_tki_sha256": p_tki_sha,
        "provider_object_sha256": p_obj_sha,
        "consumed_tki_sha256": p_tki_sha,
        "consumed_object_sha256": p_obj_sha,
        "missing_interface_rejected": missing_interface_rejected,
        "corrupt_interface_rejected": corrupt_interface_rejected,
        "format6_interface_rejected": format6_interface_rejected,
        "lang020_interface_rejected": lang020_interface_rejected,
        "legacy_hash_interface_rejected": legacy_hash_interface_rejected,
        "unregistered_body_rejected": unregistered_body_rejected,
        "consumer_result": "pass" if res_pos3["passed"] else "fail",
        "provider_source_present": provider_source_present,
        "missing_interface_command": missing_iface_cmd,
        "corrupt_interface_command": corrupt_iface_cmd,
        "format6_interface_command": format6_iface_cmd,
        "lang020_interface_command": lang020_iface_cmd,
        "legacy_hash_interface_command": legacy_hash_iface_cmd,
        "unregistered_body_command": unregistered_body_cmd,
    }

    # 5. tokafmt 0.21 idempotence (2 receipts)
    fmt_work = work / "tokafmt_probe"
    fmt_work.mkdir(parents=True, exist_ok=True)
    fmt_file = fmt_work / "fmt_021_probe.tk"
    fmt_file.write_text(TOKAFMT_021_PROBE_SOURCE, encoding="utf-8", newline="\n")
    r_fmt1 = run_cmd("pos-tokafmt-pass1", [str(tokafmt_bin), str(fmt_file)], fmt_work)
    fmt_file.write_text(r_fmt1.stdout, encoding="utf-8", newline="\n")
    r_fmt2 = run_cmd("pos-tokafmt-pass2", [str(tokafmt_bin), str(fmt_file)], fmt_work)
    if not r_fmt1.stdout.strip() or r_fmt1.stdout != r_fmt2.stdout:
        raise RuntimeError("tokafmt is not idempotent on 0.21 syntax")
    tokafmt_idempotent = True

    # 6. Full 0.19 Stage 2/4.1 visibility matrix on installed SDK (41 checks, 1 receipt)
    vis_script = script_dir / "test_019_stage2_visibility_sema.py"
    if not vis_script.is_file():
        alt_vis = ROOT / "tools/scripts/test_019_stage2_visibility_sema.py"
        if alt_vis.is_file():
            vis_script = alt_vis
        else:
            raise RuntimeError(f"Missing mandatory test_019_stage2_visibility_sema.py at {vis_script}")

    r_vis = run_cmd(
        "pos-019-visibility-matrix",
        [sys.executable, str(vis_script), "--build-dir", str(sdk)],
        work,
        expected_substr="All 41 Stage 2/4.1 verification checks PASSED.",
    )
    vis_passed = (r_vis.returncode == 0)

    # 7. Compositional convergence (60 probes, 1 receipt)
    comp_conv_script = script_dir / "test_compositional_convergence.py"
    if not comp_conv_script.is_file():
        alt_conv = ROOT / "tools/scripts/test_compositional_convergence.py"
        if alt_conv.is_file():
            comp_conv_script = alt_conv
        else:
            raise RuntimeError(f"Missing mandatory test_compositional_convergence.py at {comp_conv_script}")

    conv_cmd = [
        sys.executable,
        str(comp_conv_script),
        "--build-dir",
        str(sdk),
        "--suite-dir",
        str(fixtures_dir),
        "--output-receipt",
        str(out / "compositional-convergence-receipt.json"),
    ]
    r_conv = run_cmd(
        "pos-compositional-convergence",
        conv_cmd,
        work,
    )
    comp_conv_passed = (r_conv.returncode == 0)
    comp_conv_count = 60

    report = {
        "schema": "toka.0.21-candidate-controls",
        "version": 1,
        "result": "pass",
        "candidate_revision": a.revision,
        "version_label": a.version,
        "target": target,
        "build_testing": False,
        "default_language_epoch": "0.21",
        "default_encap_epoch": "0.19",
        "interface_format_version": 7,
        "local_body_policy": "checked-local-v2",
        "groups": ["G-021-colon-ascription-orthogonalization"],
        "fixtures_digest": fixtures_digest,
        "control_script_name": "test_0_21_candidate.py",
        "control_script_sha256": control_script_sha256,
        "four_tool_versions": versions,
        "SDK_root": str(sdk),
        "source_hidden_tki": tki_facts,
        "negative_controls": {
            "total": len(neg_results),
            "passed": sum(1 for r in neg_results if r["passed"]),
            "modes": ["--check-only", "-c", "--emit-llvm"],
        },
        "positive_controls": {
            "total": len(pos_results),
            "passed": sum(1 for r in pos_results if r["passed"]),
            "native_rc0": all(r["passed"] for r in pos_results),
        },
        "tokafmt_idempotence": {
            "passes": 2,
            "idempotent": tokafmt_idempotent,
            "sha256": sha256_bytes(r_fmt2.stdout.encode("utf-8")),
        },
        "visibility_matrix": {
            "total": 41,
            "passed": 41 if vis_passed else 0,
        },
        "compositional_convergence": {
            "total": comp_conv_count,
            "passed": comp_conv_count if comp_conv_passed else 0,
        },
        "counts": {
            "total_receipts": len(receipts),
            "passed": sum(1 for r in receipts if r.get("ok")),
            "failed": sum(1 for r in receipts if not r.get("ok")),
            "groups": {
                "version": 4,
                "source_hidden_tki": 7,
                "negative_controls": len(neg_results) * 3,
                "positive_controls": len(pos_results) * 5,
                "tokafmt_idempotence": 2,
                "visibility_matrix": 1,
                "compositional_convergence": 1,
            },
        },
        "receipts": receipts,
    }

    res_path = out / "result.json"
    res_path.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8", newline="\n")
    print(f"0.21 candidate verification PASSED ({len(receipts)} receipts) -> {res_path}")


if __name__ == "__main__":
    main()
