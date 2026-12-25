#!/usr/bin/env python3
"""
Toka 0.21.0 Colon Ascription (:), Inference, and `as` Orthogonalization Suite.

Covers RFC Section 5:
  1. Literal and untyped placeholder/aggregate positive & negative controls.
  2. Variables, hatted handles, and typed expressions rejected with E0497 across
     --check-only, -c, and --emit-llvm with zero residual .o/.ll artifacts.
  3. Pre-fold and const-generic anti-bypass probes across all three modes.
  4. Pre-existing error precedence (no cascading E0497).
  5. `as` conversion positive & R-2 / R-3 negative controls.
  6. Three-layer `.tki` isolation (version/epoch, replay hash policy binding, and
     executable-body policy/definition enforcement).
"""

import argparse
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile


REPO_ROOT = Path(__file__).resolve().parents[2]


def resolve_tokac(build_dir: Path) -> Path:
    for c in (build_dir / "bin" / "tokac", build_dir / "bin" / "tokac.exe"):
        if c.exists():
            return c.resolve()
    raise FileNotFoundError(f"tokac not found under {build_dir / 'bin'}")


def run_cmd(argv, cwd: Path, env=None):
    merged_env = dict(os.environ)
    merged_env["TOKA_LIB"] = str(REPO_ROOT / "lib")
    if env:
        merged_env.update(env)
    proc = subprocess.run(
        [str(x) for x in argv],
        cwd=str(cwd),
        env=merged_env,
        text=True,
        capture_output=True,
        timeout=90,
    )
    sig = -proc.returncode if proc.returncode < 0 else 0
    return {
        "argv": [str(x) for x in argv],
        "cwd": str(cwd),
        "exit_code": proc.returncode,
        "signal": sig,
        "stdout": proc.stdout,
        "stderr": proc.stderr,
    }


def extract_diagnostics(stderr_text: str):
    clean = re.sub(r"\x1b\[[0-9;]*m", "", stderr_text)
    pattern = re.compile(
        r"(error|warning)\[(E\d+|W\d+)\]: ([^\n]+)\n\s*-->\s*((?:[A-Za-z]:[\\/])?[^\n:]*):(\d+):(\d+)"
    )
    diags = []
    for m in pattern.finditer(clean):
        diags.append({
            "level": m.group(1),
            "code": m.group(2),
            "message": m.group(3),
            "file": m.group(4),
            "line": int(m.group(5)),
            "col": int(m.group(6)),
        })
    return diags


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


def run_source_probe(
    tokac: Path,
    work_root: Path,
    group_id: str,
    probe_id: str,
    source: str,
    expect_pass: bool,
    expected_diag: str = None,
    forbidden_diags=None,
    require_exact_diag_first: bool = True,
    description: str = "",
):
    forbidden_diags = list(forbidden_diags or [])
    probe_dir = work_root / "probes" / group_id
    probe_dir.mkdir(parents=True, exist_ok=True)
    src_path = probe_dir / f"{probe_id}.tk"
    src_path.write_text(source, encoding="utf-8", newline="\n")

    obj_path = probe_dir / f"{probe_id}.o"
    ll_path = probe_dir / f"{probe_id}.ll"
    exe_suffix = ".exe" if os.name == "nt" else ".bin"
    bin_path = probe_dir / f"{probe_id}{exe_suffix}"
    for p in (obj_path, ll_path, bin_path):
        p.unlink(missing_ok=True)

    check_res = run_cmd([tokac, "--check-only", src_path], probe_dir)
    obj_res = run_cmd([tokac, "-c", src_path, "-o", obj_path], probe_dir)
    ir_res = run_cmd([tokac, "--emit-llvm", src_path, "-o", ll_path], probe_dir)

    o_exists = obj_path.exists()
    ll_exists = ll_path.exists()

    run_res = None
    build_bin_res = None
    bin_exists = False
    if expect_pass:
        build_bin_res = run_cmd([tokac, src_path, "-o", bin_path], probe_dir)
        bin_exists = bin_path.exists()
        if build_bin_res["exit_code"] == 0 and bin_exists:
            run_res = run_cmd([bin_path], probe_dir)

    for p in (obj_path, ll_path, bin_path):
        p.unlink(missing_ok=True)

    check_errs = [d for d in extract_diagnostics(check_res["stderr"]) if d["level"] == "error"]
    obj_errs = [d for d in extract_diagnostics(obj_res["stderr"]) if d["level"] == "error"]
    ir_errs = [d for d in extract_diagnostics(ir_res["stderr"]) if d["level"] == "error"]

    if expect_pass:
        passed = (
            check_res["exit_code"] == 0
            and obj_res["exit_code"] == 0
            and ir_res["exit_code"] == 0
            and check_res["signal"] == 0
            and obj_res["signal"] == 0
            and ir_res["signal"] == 0
            and o_exists
            and ll_exists
            and build_bin_res is not None
            and build_bin_res["exit_code"] == 0
            and bin_exists
            and run_res is not None
            and run_res["exit_code"] == 0
            and run_res["signal"] == 0
            and all(c not in [d["code"] for d in check_errs] for c in forbidden_diags)
        )
    else:
        def mode_ok(res, errs):
            codes = [d["code"] for d in errs]
            if res["exit_code"] != 1 or res["signal"] != 0:
                return False
            if not errs:
                return False
            if expected_diag:
                if require_exact_diag_first and errs[0]["code"] != expected_diag:
                    return False
                if expected_diag not in codes:
                    return False
            for fb in forbidden_diags:
                if fb in codes:
                    return False
            return True

        passed = (
            not o_exists
            and not ll_exists
            and mode_ok(check_res, check_errs)
            and mode_ok(obj_res, obj_errs)
            and mode_ok(ir_res, ir_errs)
        )

    return {
        "group_id": group_id,
        "probe_id": probe_id,
        "description": description,
        "expect_pass": expect_pass,
        "expected_diag": expected_diag,
        "forbidden_diags": forbidden_diags,
        "passed": passed,
        "artifacts": {"o_exists": o_exists, "ll_exists": ll_exists},
        "check_err_codes": [d["code"] for d in check_errs],
        "obj_err_codes": [d["code"] for d in obj_errs],
        "ir_err_codes": [d["code"] for d in ir_errs],
        "check_stderr": check_res["stderr"],
        "run_exit_code": run_res["exit_code"] if run_res else None,
    }


def run_tki_case(tokac: Path, case_dir: Path, case_id: str, mod_name: str,
                 tki_text: str, consumer_src: str, expected_diag: str,
                 description: str):
    case_dir.mkdir(parents=True, exist_ok=True)
    (case_dir / f"{mod_name}.tki").write_text(tki_text, encoding="utf-8", newline="\n")
    consumer_tk = case_dir / "consumer.tk"
    consumer_tk.write_text(consumer_src, encoding="utf-8", newline="\n")
    obj_path = case_dir / "consumer.o"
    ll_path = case_dir / "consumer.ll"
    for p in (obj_path, ll_path):
        p.unlink(missing_ok=True)

    check_res = run_cmd([tokac, "--check-only", consumer_tk], case_dir)
    obj_res = run_cmd([tokac, "-c", consumer_tk, "-o", obj_path], case_dir)
    ir_res = run_cmd([tokac, "--emit-llvm", consumer_tk, "-o", ll_path], case_dir)
    o_exists = obj_path.exists()
    ll_exists = ll_path.exists()
    for p in (obj_path, ll_path):
        p.unlink(missing_ok=True)

    check_codes = [d["code"] for d in extract_diagnostics(check_res["stderr"]) if d["level"] == "error"]
    obj_codes = [d["code"] for d in extract_diagnostics(obj_res["stderr"]) if d["level"] == "error"]
    ir_codes = [d["code"] for d in extract_diagnostics(ir_res["stderr"]) if d["level"] == "error"]

    passed = (
        not o_exists
        and not ll_exists
        and check_res["exit_code"] == 1
        and obj_res["exit_code"] == 1
        and ir_res["exit_code"] == 1
        and expected_diag in check_codes
        and expected_diag in obj_codes
        and expected_diag in ir_codes
    )
    return {
        "group_id": "G6_TKI",
        "probe_id": case_id,
        "description": description,
        "expect_pass": False,
        "expected_diag": expected_diag,
        "passed": passed,
        "check_err_codes": check_codes,
        "check_stderr": check_res["stderr"],
    }


def execute_suite(tokac: Path, work_root: Path):
    results = []

    # ------------------------------------------------------------------
    # Group 1: Literal & untyped placeholder/aggregate positive & negative
    # ------------------------------------------------------------------
    results.append(run_source_probe(
        tokac, work_root, "G1", "g1_01_valid_literals_and_inference_pos",
        """import core/types::{Addr}
import core/option::{Option}
import core/traits::{@Encap}
import std/task::{block_on}

shape Node(val: i32)
shape Cfg(limit: usize = 16:usize)
shape Token(pub value: i32)
impl Token@Encap {
    fn drop(self#) {}
}

fn ret_lit() -> usize {
    return 7:usize
}

fn add_decl(x: i32, step: usize = 0:usize) -> i32 {
    return x + (step as i32)
}

fn make_token() -> async ^Token {
    return new Token(value = 17)
}

fn inner_async<T>(cede v: T) -> async T {
    return cede v
}

fn relay_async_inline<T>(cede v: T) -> async T {
    auto got = inner_async<T>(cede v).await
    return cede got
}

fn relay_async_split<T>(cede v: T) -> async T {
    auto h = inner_async<T>(cede v)
    auto got = h.await
    return cede got
}

fn main() -> i32 {
    auto u = 0:usize
    auto f = 0.0:f32
    auto neg = -1:i32
    auto bit = (~1):i32
    auto ch = 48:char
    auto a = 0:Addr
    auto ?q = null:?i32
    auto ?un = uninit:?Node
    auto nd = uninit:Node
    init nd = Node(val = 5)
    auto buf = [0; 16]:[u32; 16]
    auto b0 = 1:u8
    auto b1 = 2:u8
    auto b2 = 3:u8
    auto b3 = 4:u8
    auto arr = [b0, b1, b2, b3]:[u8; 4]
    auto rec = (x = 1):(x: i32)
    auto rec_null = (p = null) : (p: ?i32)
    auto rec_raw = (p = *neg) : (p: ?i32)
    auto u8_src = 7:u8
    auto rec_widen = (x = u8_src) : (x: i32)
    auto rec_cb = (cb = { x => x + 1 }) : (cb: fn(i32) -> i32)
    auto u_unit = () : ()
    auto cb = { x => x + 1 }:fn(i32) -> i32
    auto cfg = Cfg(..)
    auto passed_if = if true { pass 11:usize } else { pass 12:usize }
    auto passed_match = match 1 { 1 => { pass 21:u16 } _ => { pass 22:u16 } }

    // AI Completion Card Option<&i32> borrowed scalar copy pattern (zero :i32 on value)
    auto backing = 12:i32
    auto opt = Option<&i32>::Some(&backing)
    auto total# = 0:i32
    match opt {
        auto Option<&i32>::Some(&value) => {
            auto copied = value
            total += copied
            total += value
        }
        Option<&i32>::None => {}
    }

    // Whole-value TaskHandle WaitExpr propagation + nested generic async .await without :T
    auto ^tok = block_on(make_token())
    auto ^t2 = new Token(value = 23)
    auto ^t3 = new Token(value = 29)
    auto ^tok_inline = block_on(relay_async_inline<^Token>(cede ^t2))
    auto ^tok_split = block_on(relay_async_split<^Token>(cede ^t3))

    if u != 0:usize || f != 0.0:f32 || bit != -2 || (ch as u8) != 48:u8 || a != 0:Addr {
        return 1
    }
    if ?q != null || nd.val != 5 || buf[0] != 0:u32 || arr[3] != 4:u8 || rec.x != 1 {
        return 2
    }
    if cb(neg) != 0 || add_decl(1, ..) != 1 || add_decl(1, 2:usize) != 3 || total != 24 {
        return 3
    }
    if ret_lit() != 7:usize || cfg.limit != 16:usize || passed_if != 11:usize || passed_match != 21:u16 {
        return 4
    }
    if tok.value != 17 || tok_inline.value != 23 || tok_split.value != 29 {
        return 5
    }
    auto rec_fn = rec_cb.cb
    if rec_widen.x != 7 || rec_fn(41) != 42 {
        return 6
    }
    auto unused_u = cede u_unit
    auto unused_rn = rec_null
    auto unused_rr = rec_raw
    return 0
}
""",
        True,
        description="Literals (decl, default, return, pass), inference, AI card Option<&i32> copy, WaitExpr & nested generic async .await without :T",
    ))

    results.append(run_source_probe(
        tokac, work_root, "G1", "g1_neg_06_uninit_read_before_init",
        """fn main() -> i32 {
    auto ?q = uninit:?i32
    if ?q == null { return 0 }
    return 1
}
""",
        False, None, forbidden_diags=["E0497"],
        description="uninit:?i32 read before initialization fails cleanly without E0497",
    ))

    results.append(run_source_probe(
        tokac, work_root, "G1", "g1_neg_07_tilde_float_not_literal_ascription",
        """fn main() -> i32 {
    auto x = (~1.5):~f64
    return 0
}
""",
        False, None,
        description="(~1.5):~f64 is rejected and not admitted as literal ascription",
    ))

    results.append(run_source_probe(
        tokac, work_root, "G1", "g1_neg_08_tilde_morphic_not_literal_ascription",
        """fn main() -> i32 {
    auto x = (~#1):~i32
    return 0
}
""",
        False, None,
        description="(~#1):~i32 is rejected and not admitted as literal ascription",
    ))

    results.append(run_source_probe(
        tokac, work_root, "G1", "g1_neg_09_anon_rec_null_nonnull_raw",
        """fn main() -> i32 {
    auto rec = (p = null) : (p: *i32)
    return 0
}
""",
        False, "E04606",
        description="(p = null) : (p: *i32) rejects null assigned to non-null raw field -> E04606",
    ))

    results.append(run_source_probe(
        tokac, work_root, "G1", "g1_neg_10_anon_rec_readonly_ref_write_escalation",
        """fn mutate(rec: (r: &i32#)) {
    auto &r# = rec.&r
    r = 99
}
fn main() -> i32 {
    auto ro = 42:i32
    mutate((r = &ro) : (r: &i32#))
    return ro
}
""",
        False, "E04606",
        description="P0 security: (r = &ro) : (r: &i32#) cannot elevate read-only ref to writable ref",
    ))

    results.append(run_source_probe(
        tokac, work_root, "G1", "g1_neg_11_anon_rec_readonly_raw_write_escalation",
        """fn main() -> i32 {
    auto ro = 42:i32
    auto rec1 = (p = *ro) : (p: *i32#)
    auto rec2 = (p = *ro) : (p: ?i32#)
    return 0
}
""",
        False, "E04606",
        description="P0 security: (p = *ro) : (p: *i32# / ?i32#) cannot elevate read-only raw ptr to writable pointee",
    ))

    results.append(run_source_probe(
        tokac, work_root, "G1", "g1_neg_01_null_nonnull_raw",
        """fn main() -> i32 {
    auto *p = null:*i32
    return 0
}
""",
        False, "E0483", forbidden_diags=["E0497"],
        description="null:*i32 fails with E0483 and not E0497",
    ))

    results.append(run_source_probe(
        tokac, work_root, "G1", "g1_neg_02_todo_nonnull_raw",
        """fn main() -> i32 {
    auto *p = todo:*i32
    return 0
}
""",
        False, "E04603", forbidden_diags=["E0497"],
        description="todo:*i32 fails with E04603 and not E0497",
    ))

    results.append(run_source_probe(
        tokac, work_root, "G1", "g1_neg_03_str_lit_mismatch",
        """fn main() -> i32 {
    auto x = "hello":i32
    return x
}
""",
        False, "E04606", forbidden_diags=["E0497"],
        description='"hello":i32 fails with E04606 and not E0497',
    ))

    results.append(run_source_probe(
        tokac, work_root, "G1", "g1_neg_04_float_lit_mismatch",
        """fn main() -> i32 {
    auto x = 0.5:i32
    return x
}
""",
        False, "E04606", forbidden_diags=["E0497"],
        description="0.5:i32 fails with E04606 and not E0497",
    ))

    results.append(run_source_probe(
        tokac, work_root, "G1", "g1_neg_05_anon_record_field_mismatch",
        """fn main() -> i32 {
    auto r = (x = 1):(y: i32)
    return 0
}
""",
        False, "E04606", forbidden_diags=["E0497"],
        description="(x = 1):(y: i32) fails with E04606 and not E0497",
    ))

    # ------------------------------------------------------------------
    # Group 2: Variables, hatted handles & typed expressions reject `: T` with E0497
    # ------------------------------------------------------------------
    g2_cases = [
        ("g2_01_var_same_type", """fn main() -> i32 {
    auto a = 1:i32
    auto b = a:i32
    return b
}
""", "a:i32"),
        ("g2_02_var_diff_type", """fn main() -> i32 {
    auto a = 1:i32
    auto b = a:i64
    return b as i32
}
""", "a:i64"),
        ("g2_03_raw_same_type", """fn main() -> i32 {
    auto a = 1:i32
    auto *p = *a:*i32
    return 0
}
""", "*a:*i32"),
        ("g2_04_raw_read_with_colon", """fn main() -> i32 {
    auto a = 1:i32
    auto *p = *a
    auto y = unsafe (*p:i32)
    return y
}
""", "*p:i32"),
        ("g2_05_raw_to_mayzero_colon", """fn main() -> i32 {
    auto a = 1:i32
    auto ?q = *a:?i32
    return 0
}
""", "*a:?i32"),
        ("g2_06_ref_colon", """fn main() -> i32 {
    auto a = 1:i32
    auto y = (&a):i32
    return y
}
""", "(&a):i32"),
        ("g2_07_unique_handle_colon", """shape Cell(v: i32)
fn main() -> i32 {
    auto ^v = new Cell(v = 1)
    auto ^w = ^v:^Cell
    return w.v
}
""", "^v:^Cell"),
        ("g2_08_shared_handle_colon", """shape Node(val: i32)
fn main() -> i32 {
    auto ~n = new Node(val = 1)
    auto ~m = ~n:~Node
    return m.val
}
""", "~n:~Node"),
        ("g2_09_multilayer_raw_colon", """fn main() -> i32 {
    auto a = 1:i32
    auto ?qa = *a as ?i32
    auto *#?pq = *?qa
    auto ??r = *?pq:??i32
    return 0
}
""", "*?pq:??i32"),
        ("g2_10_member_access_colon", """shape Point(x: i32)
fn main() -> i32 {
    auto p = Point(x = 1)
    return p.x:i32
}
""", "p.x:i32"),
        ("g2_11_call_colon", """fn foo() -> i32 { return 7 }
fn main() -> i32 {
    return foo():i32
}
""", "foo():i32"),
        ("g2_12_init_struct_colon", """shape Point(x: i32)
fn main() -> i32 {
    auto p = Point(x = 1):Point
    return p.x
}
""", "Point(x = 1):Point"),
        ("g2_13_nested_as_colon", """fn main() -> i32 {
    auto a = 1:i32
    auto b = (a as i64):i64
    return b as i32
}
""", "(a as i64):i64"),
        ("g2_14_nested_array_elem_colon", """fn main() -> i32 {
    auto a = 1:u8
    auto b = 2:u8
    auto arr = [a:u8, b]
    return arr[0] as i32
}
""", "[a:u8, b]"),
        ("g2_15_nested_record_field_colon", """fn main() -> i32 {
    auto a = 1:i32
    auto rec = (x = a:i32)
    return rec.x
}
""", "(x = a:i32)"),
        ("g2_16_binary_op_colon", """fn main() -> i32 {
    return (1 + 2):i32
}
""", "(1 + 2):i32"),
        ("g2_17_if_expr_colon", """fn main() -> i32 {
    auto c = true
    auto v = (if (c) { pass 1 } else { pass 2 }):i32
    return v
}
""", "(if (c) ...):i32"),
        ("g2_18_unsafe_handle_colon", """fn main() -> i32 {
    auto a = 1:i32
    auto *p = (unsafe (*a)):*i32
    return 0
}
""", "(unsafe (*a)):*i32"),
        ("g2_19_unsafe_value_colon", """fn main() -> i32 {
    auto a = 1:i32
    auto *p = *a
    auto y = (unsafe (*p)):i32
    return y
}
""", "(unsafe (*p)):i32"),
        ("g2_20_cede_colon", """fn main() -> i32 {
    auto x = 1:i32
    auto y = (cede x):i32
    return y
}
""", "(cede x):i32"),
        ("g2_21_closure_var_colon", """fn main() -> i32 {
    auto cb = { x => x + 1 }:fn(i32) -> i32
    auto cb2 = cb:fn(i32) -> i32
    return cb2(1)
}
""", "cb:fn(i32) -> i32"),
        ("g2_22_safe_raw_ptr_bare_rhs_colon", """fn main() -> i32 {
    auto a = 1:i32
    auto *p = *a:i32
    return 0
}
""", "auto *p = *a:i32"),
        ("g2_23_ref_hat_rhs_colon", """fn main() -> i32 {
    auto a = 1:i32
    auto &r = &a:&i32
    return r
}
""", "auto &r = &a:&i32"),
        ("g2_24_member_ref_entry_colon", """shape Info(value: i32)
fn main() -> i32 {
    auto info = Info(value = 7)
    auto &r = info.&value:&i32
    return r
}
""", "info.&value:&i32"),
        ("g2_25_await_colon", """fn step() -> async i32 { return 7 }
fn caller() -> async i32 {
    auto fut = step()
    auto v = fut.await:i32
    return v
}
fn main() -> i32 { return 0 }
""", "fut.await:i32"),
        ("g2_26_wait_colon", """fn step() -> async i32 { return 7 }
fn main() -> i32 {
    auto handle = step()
    auto v = handle.wait:i32
    return v
}
""", "handle.wait:i32"),
        ("g2_27_double_ascription", """fn main() -> i32 {
    auto u = (0:usize):usize
    return u as i32
}
""", "(0:usize):usize"),
        ("g2_28_as_then_colon", """fn main() -> i32 {
    auto f = (0 as f32):f32
    return f as i32
}
""", "(0 as f32):f32"),
        ("g2_29_unsafe_int_colon", """fn main() -> i32 {
    auto v = (unsafe (0)):i32
    return v
}
""", "(unsafe (0)):i32"),
    ]
    for pid, src, desc in g2_cases:
        results.append(run_source_probe(
            tokac, work_root, "G2", pid, src,
            False, "E0497",
            description=f"{desc} rejected with E0497 across all 3 modes",
        ))

    # ------------------------------------------------------------------
    # Group 3: Pre-fold & const-generic anti-bypass
    # ------------------------------------------------------------------
    g3_cases = [
        ("g3_01_str_eq_fold", """fn main() -> i32 {
    auto b = ("a" == "a"):bool
    if b { return 0 }
    return 1
}
""", '("a" == "a"):bool'),
        ("g3_02_is_pointer_fold", """import core/comptime::{is_pointer}
fn main() -> i32 {
    auto b = is_pointer<i32>():bool
    if b { return 1 }
    return 0
}
""", "is_pointer<i32>():bool"),
        ("g3_03_reflect_field_offset", """shape Point(x: i32)
fn check_t<T>() -> usize {
    for auto field in reflect<T>().fields {
        return field.offset:usize
    }
    return 0:usize
}
fn main() -> i32 {
    return check_t<Point>() as i32
}
""", "field.offset:usize"),
        ("g3_04_reflect_field_get", """shape User(age: i32)
fn read_first<T>(u: T) -> i32 {
    for auto field in reflect<T>().fields {
        return field.get(u):i32
    }
    return 0
}
fn main() -> i32 {
    return read_first(User(age = 5))
}
""", "field.get(u):i32"),
        ("g3_05_const_generic_param", """fn g<N_: usize>() -> usize {
    return N_:usize
}
fn main() -> i32 {
    return g<4>() as i32
}
""", "N_:usize inside generic fn"),
    ]
    for pid, src, desc in g3_cases:
        results.append(run_source_probe(
            tokac, work_root, "G3", pid, src,
            False, "E0497",
            description=f"Anti-bypass: {desc} rejected with E0497",
        ))

    # ------------------------------------------------------------------
    # Group 4: Pre-existing error precedence (no cascading E0497)
    # ------------------------------------------------------------------
    results.append(run_source_probe(
        tokac, work_root, "G4", "g4_01_raw_read_outside_unsafe_with_colon",
        """fn main() -> i32 {
    auto x = 42:i32
    auto *p = *x
    auto y = p:i32
    return y
}
""",
        False, "E0625", forbidden_diags=["E0497"],
        description="p:i32 outside unsafe fails with E0625 only, zero E0497 cascade",
    ))

    results.append(run_source_probe(
        tokac, work_root, "G4", "g4_02_raw_member_outside_unsafe_with_colon",
        """shape Data(val: i32)
fn main() -> i32 {
    auto d = Data(val = 7)
    auto *p = *d
    auto v = p.val:i32
    return v
}
""",
        False, "E0625", forbidden_diags=["E0497"],
        description="p.val:i32 outside unsafe fails with E0625 only, zero E0497 cascade",
    ))

    results.append(run_source_probe(
        tokac, work_root, "G4", "g4_03_undeclared_var_with_colon",
        """fn main() -> i32 {
    auto x = nope:i32
    return x
}
""",
        False, "E0402", forbidden_diags=["E0497"],
        description="nope:i32 fails with E0402 only, zero E0497 cascade",
    ))

    results.append(run_source_probe(
        tokac, work_root, "G4", "g4_04_param_type_side_sigil_sanity",
        """fn bad(p: *i32) -> i32 {
    return 0
}
fn main() -> i32 {
    return 0
}
""",
        False, "E0494", forbidden_diags=["E0497"],
        description="fn bad(p: *i32) rejects type-side sigil with E0494",
    ))

    results.append(run_source_probe(
        tokac, work_root, "G4", "g4_05_target_type_handle_grammar_no_e0497",
        """fn main() -> i32 {
    auto a = 1:i32
    auto *x = a:*~i32
    return 0
}
""",
        False, "E0492", forbidden_diags=["E0497"],
        description="a:*~i32 fails target-type validateHandleGrammar with E0492 only, zero E0497 cascade",
    ))

    # ------------------------------------------------------------------
    # Group 5: `as` conversions positive + negative (R-2, R-3)
    # ------------------------------------------------------------------
    results.append(run_source_probe(
        tokac, work_root, "G5", "g5_01_valid_as_conversions_pos",
        """type UserId = u64

fn main() -> i32 {
    auto a# = 10:i32
    auto c = a as i64
    auto ?q = *a as ?i32
    auto *p# = *a
    auto **pp = **p
    auto ?*qp = **pp as ?*i32
    auto ?#qm = *p as ?i32
    auto *#?pq = *?qm
    auto ??qq = *?pq as ??i32
    auto uid = 1 as UserId

    if c != 10:i64 || ?q == null || ?*qp == null || ??qq == null || (uid as u64) != 1:u64 {
        return 1
    }
    return 0
}
""",
        True,
        description="Explicit `as` conversions on primitives, strong aliases, and nullable raw pointers pass",
    ))

    results.append(run_source_probe(
        tokac, work_root, "G5", "g5_neg_01_r3_inner_nullability_pp",
        """fn main() -> i32 {
    auto a = 1:i32
    auto *p = *a
    auto **pp = **p
    auto *?bad = **pp as *?i32
    return 0
}
""",
        False, "E0450",
        description="**pp as *?i32 violates R-3 inner pointee nullability invariance -> E0450",
    ))

    results.append(run_source_probe(
        tokac, work_root, "G5", "g5_neg_02_r3_inner_nullability_qp",
        """fn main() -> i32 {
    auto a = 1:i32
    auto *p = *a
    auto **pp = **p
    auto ?*qp = **pp as ?*i32
    auto ??bad = ?*qp as ??i32
    return 0
}
""",
        False, "E0450",
        description="?*qp as ??i32 violates R-3 inner pointee nullability invariance -> E0450",
    ))

    results.append(run_source_probe(
        tokac, work_root, "G5", "g5_neg_03_r2_nullable_to_nonnull",
        """fn main() -> i32 {
    auto ?q = null:?i32
    auto *bad = ?q as *i32
    return 0
}
""",
        False, "E0483",
        description="?q as *i32 violates R-2 non-null invariant -> E0483",
    ))

    results.append(run_source_probe(
        tokac, work_root, "G5", "g5_neg_04_r3_inner_nullability_ppp_mid",
        """fn main() -> i32 {
    auto a = 1:i32
    auto *p = *a
    auto **pp = **p
    auto ***ppp = ***pp
    auto *?*bad = ***ppp as *?*i32
    return 0
}
""",
        False, "E0450",
        description="***ppp as *?*i32 violates R-3 middle layer nullability invariance -> E0450",
    ))

    results.append(run_source_probe(
        tokac, work_root, "G5", "g5_neg_05_r3_inner_nullability_ppp_deep",
        """fn main() -> i32 {
    auto a = 1:i32
    auto *p = *a
    auto **pp = **p
    auto ***ppp = ***pp
    auto **?bad = ***ppp as **?i32
    return 0
}
""",
        False, "E0450",
        description="***ppp as **?i32 violates R-3 innermost pointee nullability invariance -> E0450",
    ))

    # ------------------------------------------------------------------
    # Group 6: Three-layer .tki isolation verification
    # ------------------------------------------------------------------
    tki_root = work_root / "tki_isolation"
    seed_dir = tki_root / "seed"
    seed_dir.mkdir(parents=True, exist_ok=True)
    seed_tk = seed_dir / "mod.tk"
    seed_tk.write_text(
        """fn helper(x: i32) -> i32 {
    return x + 1
}

pub fn make_cb() -> fn(i32) -> i32 {
    return { v => helper(v) }:fn(i32) -> i32
}
""",
        encoding="utf-8",
        newline="\n",
    )
    seed_build = run_cmd([tokac, "-c", "--emit-interface", seed_tk, "-o", seed_dir / "mod.o"], seed_dir)
    if seed_build["exit_code"] != 0:
        raise RuntimeError(f"Failed to build seed interface: {seed_build['stderr']}")
    seed_tk.unlink()
    seed_tki = (seed_dir / "mod.tki").read_text(encoding="utf-8")

    consumer_src = """import ./mod::{make_cb}

fn main() -> i32 {
    auto cb = make_cb()
    if cb(41) == 42 { return 0 }
    return 1
}
"""

    # Defense 1a: stale 0.20.0-1 + 0.20
    results.append(run_tki_case(
        tokac, tki_root / "d1a_v0200", "g6_d1a_stale_0200", "mod",
        seed_tki
        .replace("// @meta compiler_version: 0.21.0-1", "// @meta compiler_version: 0.20.0-1")
        .replace("// @meta local_body_policy: checked-local-v2", "// @meta local_body_policy: checked-local-v1")
        .replace("// @meta language_epoch: 0.21", "// @meta language_epoch: 0.20"),
        consumer_src, "E0901",
        "Defense 1: stale 0.20.0-1 / epoch 0.20 rejected with E0901",
    ))

    # Defense 1b: stale 0.20.1-1 + checked-local-v1-0201 + 0.20
    results.append(run_tki_case(
        tokac, tki_root / "d1b_v0201", "g6_d1b_stale_0201", "mod",
        seed_tki
        .replace("// @meta compiler_version: 0.21.0-1", "// @meta compiler_version: 0.20.1-1")
        .replace("// @meta local_body_policy: checked-local-v2", "// @meta local_body_policy: checked-local-v1-0201")
        .replace("// @meta language_epoch: 0.21", "// @meta language_epoch: 0.20"),
        consumer_src, "E0901",
        "Defense 1: stale 0.20.1-1 / checked-local-v1-0201 rejected with E0901",
    ))

    # Defense 1c: compiler_version: any + valid hash + stale language_epoch: 0.20
    d1c_tki = rehash_tki(
        seed_tki
        .replace("// @meta compiler_version: 0.21.0-1", "// @meta compiler_version: any")
        .replace("// @meta language_epoch: 0.21", "// @meta language_epoch: 0.20"),
        include_local_policy=True,
        policy="checked-local-v2",
        language_epoch="0.20",
    )
    results.append(run_tki_case(
        tokac, tki_root / "d1c_stale_epoch", "g6_d1c_stale_epoch", "mod",
        d1c_tki, consumer_src, "E0901",
        "Defense 1: compiler_version: any + stale language_epoch: 0.20 rejected with E0901",
    ))

    # Defense 2: compiler_version: any + epoch 0.21 + legacy replay hash (no local_body_policy line in hash)
    d2_tki = rehash_tki(
        seed_tki.replace("// @meta compiler_version: 0.21.0-1", "// @meta compiler_version: any"),
        include_local_policy=False,
        language_epoch="0.21",
    )
    results.append(run_tki_case(
        tokac, tki_root / "d2_legacy_hash", "g6_d2_legacy_hash", "mod",
        d2_tki, consumer_src, "E0901",
        "Defense 2: compiler_version: any + 0.21 + legacy hash without checked-local-v2 prefix rejected with E0901",
    ))

    # Defense 3a: valid 0.21.0-1 + 0.21 + valid hash + executable FunctionDecl body, missing local_body_policy/definitions
    d3a_tki = re.sub(r"// @meta local_body_(?:policy|definitions): [^\n]*\n", "", seed_tki)
    results.append(run_tki_case(
        tokac, tki_root / "d3a_missing_policy", "g6_d3a_missing_policy", "mod",
        d3a_tki, consumer_src, "E0901",
        "Defense 3: valid 0.21.0-1 identity + body without local_body_policy rejected with E0901",
    ))

    # Defense 3b: valid 0.21.0-1 + 0.21 + valid hash + executable body f/0 not registered in local_body_definitions
    d3b_tki = re.sub(r"// @meta local_body_definitions: [^\n]*", "// @meta local_body_definitions: f/1", seed_tki)
    results.append(run_tki_case(
        tokac, tki_root / "d3b_unregistered_body", "g6_d3b_unregistered_body", "mod",
        d3b_tki, consumer_src, "E0901",
        "Defense 3: executable body f/0 omitted from local_body_definitions rejected with E0901",
    ))

    # Outcome Contract TKI roundtrip positive (verifying P0-1 exemption cleanly)
    outcome_dir = tki_root / "outcome_roundtrip"
    outcome_dir.mkdir(parents=True, exist_ok=True)
    outcome_lib = outcome_dir / "outcome_lib.tk"
    outcome_lib.write_text(
        """pub shape BuildOutcome(
    Ok(i32) |
    Err(i32)
)

pub fn try_build(init out: i32, fail: bool) -> BuildOutcome
outcomes:
    Ok => out: init
    Err => out: uninit
{
    if fail {
        return BuildOutcome::Err(1)
    }
    init out = 42:i32
    return BuildOutcome::Ok(0)
}
""",
        encoding="utf-8",
        newline="\n",
    )
    out_build = run_cmd([tokac, "-c", "--emit-interface", outcome_lib, "-o", outcome_dir / "outcome_lib.o"], outcome_dir)
    if out_build["exit_code"] != 0:
        raise RuntimeError(f"Failed to build outcome_lib interface: {out_build['stderr']}")
    outcome_lib.unlink()
    outcome_tki = (outcome_dir / "outcome_lib.tki").read_text(encoding="utf-8")
    assert "local_body_policy" not in outcome_tki and "init out = 42:i32" in outcome_tki
    out_consumer = outcome_dir / "consumer.tk"
    out_consumer.write_text(
        """import ./outcome_lib::{BuildOutcome, try_build}

fn main() -> i32 {
    auto value = uninit:i32
    match try_build(init value, false) {
        auto BuildOutcome::Ok(_) => return value - 42
        auto BuildOutcome::Err(_) => return 1
    }
}
""",
        encoding="utf-8",
        newline="\n",
    )
    out_obj = outcome_dir / "consumer.o"
    out_ir = outcome_dir / "consumer.ll"
    out_bin = outcome_dir / ("consumer.exe" if os.name == "nt" else "consumer.bin")
    oc_chk = run_cmd([tokac, "--check-only", out_consumer], outcome_dir)
    oc_obj = run_cmd([tokac, "-c", out_consumer, "-o", out_obj], outcome_dir)
    oc_ir = run_cmd([tokac, "--emit-llvm", out_consumer, "-o", out_ir], outcome_dir)
    oc_bin = run_cmd([tokac, out_consumer, outcome_dir / "outcome_lib.o", "-o", out_bin], outcome_dir)
    oc_run = run_cmd([out_bin], outcome_dir) if oc_bin["exit_code"] == 0 and out_bin.exists() else {"exit_code": -1, "signal": -1}
    outcome_passed = (
        oc_chk["exit_code"] == 0
        and oc_obj["exit_code"] == 0
        and oc_ir["exit_code"] == 0
        and oc_bin["exit_code"] == 0
        and oc_run["exit_code"] == 0
    )
    for p in (out_obj, out_ir, out_bin):
        p.unlink(missing_ok=True)
    failure_detail = oc_chk["stderr"]
    if not outcome_passed:
        failure_detail = (
            f"[chk rc={oc_chk['exit_code']}] {oc_chk['stderr']}\n"
            f"[obj rc={oc_obj['exit_code']}] {oc_obj['stderr']}\n"
            f"[ir rc={oc_ir['exit_code']}] {oc_ir['stderr']}\n"
            f"[bin rc={oc_bin['exit_code']}] {oc_bin['stderr']}\n"
            f"[run rc={oc_run['exit_code']}]"
        )
    results.append({
        "group_id": "G6_TKI",
        "probe_id": "g6_outcome_contract_roundtrip_pos",
        "description": "Outcome-contract .tki without local_body_policy compiles & runs cleanly (zero E0901)",
        "expect_pass": True,
        "expected_diag": None,
        "passed": outcome_passed,
        "check_err_codes": [d["code"] for d in extract_diagnostics(oc_chk["stderr"]) if d["level"] == "error"],
        "check_stderr": failure_detail,
    })

    # ------------------------------------------------------------------
    # Group 7: Third-round anonymous record security, CodeGen, and orthogonalization regressions
    # ------------------------------------------------------------------
    g7_cases = [
        ("g7_01_anon_rec_capturing_thin_fn_direct_neg", """fn make_bad(seed: i32) -> (cb: fn() -> i32) {
    auto y = seed + 100
    return (cb = { [cede y] => y + 1 }) : (cb: fn() -> i32)
}
fn main() -> i32 {
    auto r = make_bad(1)
    auto f = r.cb
    return f()
}
""", False, "E04606", "Capturing closure in anonymous record thin fn field rejected (direct return)"),
        ("g7_02_anon_rec_capturing_thin_fn_local_neg", """fn make_bad(seed: i32) -> (cb: fn() -> i32) {
    auto y = seed + 100
    auto rec = (cb = { [cede y] => y + 1 }) : (cb: fn() -> i32)
    return cede rec
}
fn main() -> i32 {
    auto r = make_bad(1)
    auto f = r.cb
    return f()
}
""", False, "E04606", "Capturing closure in anonymous record thin fn field rejected (via local)"),
        ("g7_03_anon_rec_capture_free_thin_fn_pos", """fn make_ok() -> (cb: fn(i32) -> i32) {
    return (cb = { x => x + 1 }) : (cb: fn(i32) -> i32)
}
fn clobber(a: i64, b: i64, c: i64, d: i64) -> i64 {
    auto buf = [a, b, c, d, a + b, c + d]
    return buf[0] + buf[5]
}
fn main() -> i32 {
    auto r = make_ok()
    auto ignored = clobber(999999:i64, 888888:i64, 777777:i64, 666666:i64)
    auto f = r.cb
    if f(41) == 42 { return 0 }
    return 1
}
""", True, None, "Capture-free closure in anonymous record thin fn uses global empty env and survives stack clobber"),
        ("g7_04_anon_rec_dyn_fn_drop_count_pos", """import core/traits::{@Encap}

shape Counter(pub val#: i32)
shape Token(pub id: i32, pub ~cnt#: Counter)
impl Token@Encap {
    fn drop(self#) {
        self.cnt.val += 1
    }
}

fn make_dyn(~cnt#: Counter) -> (cb: dyn fn() -> i32) {
    auto tok = Token(id = 42, ~cnt = ~cnt)
    return (cb = { [cede tok] => tok.id }) : (cb: dyn fn() -> i32)
}
fn clobber(a: i64, b: i64, c: i64, d: i64) -> i64 {
    auto buf = [a, b, c, d, a + b, c + d]
    return buf[0] + buf[5]
}
fn main() -> i32 {
    auto ~cnt# = new Counter(val = 0)
    {
        auto r = make_dyn(~cnt)
        auto ignored = clobber(999999:i64, 888888:i64, 777777:i64, 666666:i64)
        auto f = r.cb
        if f() != 42 { return 1 }
    }
    if cnt.val == 1 { return 0 }
    return 2
}
""", True, None, "Capturing dyn fn closure in anonymous record survives stack clobber and drops Token once"),
        ("g7_05_anon_rec_pointee_width_mut_ref_neg", """fn main() -> i32 {
    auto tiny# = 1:i8
    auto rec = (r = &tiny) : (r: &i64#)
    return 0
}
""", False, "E04606", "Mutable ref pointee width escalation &i8# -> &i64# rejected"),
        ("g7_06_anon_rec_pointee_width_ref_neg", """fn main() -> i32 {
    auto tiny = 1:i8
    auto rec = (r = &tiny) : (r: &i64)
    return 0
}
""", False, "E04606", "Immutable ref pointee width escalation &i8 -> &i64 rejected"),
        ("g7_07_anon_rec_pointee_width_mut_raw_neg", """fn widen_raw(*p#: i8) -> i32 {
    unsafe {
        auto rec = (p = *p) : (p: *i64#)
        return 0
    }
}
fn main() -> i32 {
    return 0
}
""", False, "E04606", "Mutable raw pointer pointee width escalation *i8# -> *i64# rejected"),
        ("g7_08_anon_rec_pointee_width_nullable_raw_neg", """fn main() -> i32 {
    auto tiny = 1:i8
    auto rec = (p = *tiny) : (p: ?i64)
    return 0
}
""", False, "E04606", "Nullable raw pointer pointee width escalation *i8 -> ?i64 rejected"),
        ("g7_09_anon_rec_named_shape_neg", """shape Holder(pub x: i32)
fn main() -> i32 {
    auto h = (x = 1) : Holder
    return h.x - 1
}
""", False, "E04606", "Anonymous record ascribed to named ShapeType rejected with E04606 (no E0740)"),
        ("g7_10_anon_rec_named_ptr_shape_neg", """shape PtrHolder(pub ?p: i32)
fn main() -> i32 {
    auto h = (p = null) : PtrHolder
    return 0
}
""", False, "E04606", "Anonymous record with null ascribed to named PtrHolder rejected with E04606 (no E0740)"),
        ("g7_11_anon_rec_lossy_narrow_u8_neg", """fn main() -> i32 {
    auto big = 300:i32
    auto rec = (x = big) : (x: u8)
    return rec.x as i32
}
""", False, "E04606", "Lossy scalar narrowing big_i32 -> u8 via colon record ascription rejected"),
        ("g7_12_anon_rec_signed_to_unsigned_neg", """fn main() -> i32 {
    auto neg = -1:i32
    auto rec = (x = neg) : (x: u64)
    return 0
}
""", False, "E04606", "Signed-to-unsigned i32 -> u64 via colon record ascription rejected"),
        ("g7_13_anon_rec_lossy_float_neg", """fn main() -> i32 {
    auto val = 1.25:f64
    auto rec = (x = val) : (x: f32)
    return 0
}
""", False, "E04606", "Lossy float narrowing f64 -> f32 via colon record ascription rejected"),
        ("g7_14_anon_rec_explicit_as_pos", """fn main() -> i32 {
    auto big = 300:i32
    auto rec = (x = big as u8) : (x: u8)
    if rec.x as i32 == 44 { return 0 }
    return 1
}
""", True, None, "Explicit big_i32 as u8 inside typed anonymous record compiles & runs cleanly"),
        ("g7_15_anon_rec_array_to_raw_ptr_neg", """import core/types::{Addr}
fn main() -> i32 {
    auto arr = [0x41424344, 0x1122, 0x55667788, 0x99aa]:[i32; 4]
    auto rec = (sentinel = 555:i64, p = arr) : (sentinel: i64, p: *i32)
    auto *ptr = rec.*p
    auto forged_addr = *ptr as Addr
    if forged_addr == 0x0000112241424344:Addr {
        return 97
    }
    return 88
}
""", False, "E04606", "Array value cannot decay to raw pointer field in typed anonymous record"),
        ("g7_16_anon_rec_ref_to_val_neg", """fn main() -> i32 {
    auto a = 42:i32
    auto rec = (x = &a, y = 77:i32) : (x: i32, y: i32)
    if rec.x == 42 && rec.y == 77 { return 0 }
    return 92
}
""", False, "E04606", "Explicit reference &a cannot coerce to scalar value field in typed anonymous record"),
        ("g7_17_global_null_nonzero_raw_neg", """auto *P = null:*i32
fn main() -> i32 {
    return 0
}
""", False, "E0483", "Top-level global null:*i32 rejected with E0483"),
        ("g7_18_global_var_ascription_neg", """auto A = 1:i32
auto B = A:i32
fn main() -> i32 {
    return B
}
""", False, "E0497", "Top-level global variable ascription A:i32 rejected with E0497"),
        ("g7_19_global_binop_ascription_neg", """auto G = (1 + 2):i32
fn main() -> i32 {
    return G
}
""", False, "E0497", "Top-level global binary expression ascription rejected with E0497"),
        ("g7_20_global_const_untyped_ascription_neg", """const CA: i32 = 1
const CB = CA:i32
fn main() -> i32 {
    return CB
}
""", False, "E0497", "Top-level untyped const ascription CA:i32 rejected with E0497"),
        ("g7_21_global_const_typed_ascription_neg", """const CA: i32 = 1
const CC: i32 = CA:i32
fn main() -> i32 {
    return CC
}
""", False, "E0497", "Top-level typed const ascription CA:i32 rejected with E0497"),
        ("g7_22_global_literal_mismatch_neg", """auto BAD = "hello":i32
fn main() -> i32 {
    return 0
}
""", False, "E04606", "Top-level global literal mismatch 'hello':i32 rejected with E04606"),
        ("g7_23_global_unit_and_anon_rec_pos", """auto G_UNIT = () : ()
auto G_REC = (x = 1) : (x: i64)
fn main() -> i32 {
    if G_REC.x == 1:i64 { return 0 }
    return 1
}
""", True, None, "Top-level Unit and typed anonymous record constants compile and run cleanly"),
        ("g7_24_nested_materialized_anon_rec_widening_neg", """fn main() -> i32 {
    auto inner_var = (x = 7:u8)
    auto r2 = (inner = inner_var) : (inner: (x: i32))
    return r2.inner.x
}
""", False, "E04606", "Materialized nested anonymous record variable cannot widen inside outer record ascription"),
        ("g7_25_nested_literal_anon_rec_widening_pos", """fn main() -> i32 {
    auto a = 7:u8
    auto r = (inner = (x = a)) : (inner: (x: i32))
    if r.inner.x == 7 { return 0 }
    return 1
}
""", True, None, "Nested literal anonymous record contextual widening compiles and runs cleanly"),
        ("g7_26_untriggered_default_value_ascription_neg", """shape Cfg(pub limit: usize = (1 + 2):usize)
fn f(step: usize = (1 + 2):usize) -> usize {
    return step
}
fn main() -> i32 {
    return 0
}
""", False, "E0497", "Untriggered shape and function default value expression ascriptions rejected with E0497"),
    ]
    for pid, src, expect_pass, exp_diag, desc in g7_cases:
        results.append(run_source_probe(
            tokac, work_root, "G7_REGRESSION", pid, src,
            expect_pass, exp_diag,
            forbidden_diags=["E0740"],
            description=desc,
        ))

    passed_count = sum(1 for r in results if r["passed"])
    return {
        "tokac": str(tokac),
        "total": len(results),
        "passed": passed_count,
        "all_passed": passed_count == len(results),
        "failed_items": [r["probe_id"] for r in results if not r["passed"]],
        "results": results,
    }


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--build-dir", default=str(REPO_ROOT / "build"))
    parser.add_argument("--output-receipt", default=None)
    args = parser.parse_args()

    tokac = resolve_tokac(Path(args.build_dir).resolve())
    with tempfile.TemporaryDirectory(prefix="toka-colon-0210-") as tmp:
        payload = execute_suite(tokac, Path(tmp))

    if args.output_receipt:
        out_path = Path(args.output_receipt).resolve()
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_text(json.dumps(payload, indent=2, ensure_ascii=False), encoding="utf-8", newline="\n")

    print(
        f"toka_colon_ascription_0210: passed={payload['passed']}/{payload['total']}, "
        f"all_passed={payload['all_passed']}"
    )
    if not payload["all_passed"]:
        for item in payload["results"]:
            if not item["passed"]:
                print(f"FAIL {item['probe_id']}: expected={item['expected_diag']} got={item['check_err_codes']}\n{item['check_stderr']}", file=sys.stderr)
        sys.exit(1)


if __name__ == "__main__":
    main()
