#!/usr/bin/env python3
"""Offline verifier unit tests. Synthetic rows never qualify an SDK."""

import copy
import hashlib
import json
from pathlib import Path
import tempfile
import unittest

import release_gate
import release_platform_policy as policy
import test_release_platform_policy as cases
import verify_qualified_draft as draft
import verify_release_promotion as promotion
import verify_release_qualification as qualification
from test_release_workflow import report


TAG = "v0.22.0"
ROOT = Path(__file__).resolve().parents[2]


def digest(value):
    return hashlib.sha256(value.encode()).hexdigest()


def proof(target):
    manifest = policy.get_bundle_manifest()
    sdk, work, scripts, python = "/sdk", "/work", "/scripts", "/bin/python3"
    rows = []
    for name, folder, argv, diagnostic in policy.commands_022(sdk, work, scripts, python):
        stdout, stderr = "", ""
        if name.startswith("version-"):
            stdout = "tool version 0.22.0"
        if name.startswith("format-"):
            stdout = "fn main() -> i32 { return 0 }"
        if name == "visibility":
            stdout = "All 41 Stage 2/4.1 verification checks PASSED."
        if name == "convergence":
            stdout = "All 60 Compositional Convergence probes passed successfully"
        if name == "evidence":
            def record(op, **facts):
                return dict(rule="DYN-DISPATCH-001", operation=op, decision="Allow", dyn=facts)
            slots = [dict(method=m, slot=i, default=i == 2)
                     for i, m in enumerate(("value", "advance", "offset"))]
            records = [record("DynForward"), record("DynErasure", targets=slots, bindings=[{"name":"Item"}])]
            records.extend(record("DynCall", method=m["method"], slot=m["slot"],
                                  permission="exclusive" if m["slot"] == 1 else "shared") for m in slots)
            stdout = json.dumps(dict(schema="toka.semantic-evidence-view", version=2,
                                     result="passed", records=records))
        if diagnostic == "E0901":
            stderr = "error[E0901]: " + policy.INCOMPATIBLE_022[name]
        elif diagnostic:
            stdout = json.dumps(dict(diagnostics=[dict(severity="error", code=diagnostic)]))
        row = dict(name=name, cwd=str(Path(work) / folder), argv=argv, exit_code=int(bool(diagnostic)),
                   diagnostic=diagnostic, artifacts_absent=bool(diagnostic), stdout=stdout,
                   stdout_sha256=digest(stdout), stderr_sha256=digest(stderr), diagnostic_text=stderr or stdout)
        if folder.endswith("/hidden"):
            row["interface_sha256"] = digest(folder + "/provider.tki")
            if not name.endswith("-provider"):
                row.update(source_hidden=True, provider_sha256=digest(folder + "/provider.o"))
        if "-o" in argv and not diagnostic:
            row["output_sha256"] = digest(folder + "/provider.o" if name.endswith("-provider") else "output")
        if name.endswith("-run"):
            row["input_sha256"] = digest("output")
        rows.append(row)
    return dict(schema="toka.0.22-candidate-controls", version=1, result="pass",
                candidate_revision=cases.SHA, version_label=TAG, target=target,
                build_testing=False, source_dirty=False, tools={n:digest(n) for n in policy.TOOLS},
                control_script_sha256=manifest["modules"]["test_0_22_candidate.py"],
                examples=manifest["examples_022"], fixtures_digest=manifest["fixtures_digest_022"],
                interface=policy.INTERFACE_022.copy(), slots=["value", "advance", "offset"],
                default_slots=[2], sdk=sdk, work=work, scripts=scripts, python=python, receipts=rows)


class Contract022(unittest.TestCase):
    def test_platforms(self):
        for label in (TAG, "v0.22.1", "v0.22.123"):
            self.assertEqual(policy.core_targets(label), ("linux-x64", "linux-arm64", "macos-arm64"))
            self.assertEqual(policy.policy_id(label), "toka.release-platforms.0.22.v1")
            self.assertTrue(promotion.TAG.fullmatch(label))
        for label in ("v0.22.00", "v0.22.01", "v0.22.0-rc.1", "v0.23.0", "v1.0.0"):
            with self.assertRaises(ValueError):
                policy.core_targets(label)
            self.assertIsNone(promotion.TAG.fullmatch(label))
        self.assertEqual(policy.core_targets("v0.11.0"), policy.LEGACY)

    def test_pins(self):
        manifest = policy.get_bundle_manifest()
        for name, expected in manifest["modules"].items():
            self.assertEqual(hashlib.sha256((ROOT / "tools/scripts" / name).read_bytes()).hexdigest(),
                             expected, name)
        for name, expected in manifest["examples_022"].items():
            self.assertEqual(hashlib.sha256((ROOT / "examples/dyn_dispatch" / name).read_bytes()).hexdigest(),
                             expected, name)
        from test_0_22_candidate import fixture_digest
        self.assertEqual(fixture_digest(), manifest["fixtures_digest_022"])

    def test_installed_notes_match_the_patch_version(self):
        from test_0_22_candidate import check_documents
        with tempfile.TemporaryDirectory() as tmp:
            sdk = Path(tmp)
            docs = sdk / "docs"
            docs.mkdir()
            for name in ("compatibility_0.22.md", "semantic_evidence_v2.md", "release_notes_v0.22.0.md"):
                (docs / name).write_text(name)
            check_documents(sdk, TAG)
            with self.assertRaisesRegex(RuntimeError, r"release_notes_v0\.22\.1\.md"):
                check_documents(sdk, "v0.22.1")
            (docs / "release_notes_v0.22.0.md").rename(docs / "release_notes_v0.22.1.md")
            check_documents(sdk, "v0.22.1")

    def test_gate_requires_exact_installed_proof(self):
        target = policy.CORE[0]
        data = proof(target)
        smoke = dict(schema="toka.release-package-smoke", count=12, candidate_022=data)
        gate = report(target, cases.SHA, TAG)
        stage = gate["stages"][-1]
        stage["counts"] = release_gate.parse_counts("package_smoke", json.dumps(smoke))
        self.assertEqual(qualification.report_errors(gate, cases.SHA, TAG), [])
        mutations = [
            ("no controls", lambda p: p.clear()),
            ("bad profile", lambda p: p.update(build_testing=True)),
            ("wrong target", lambda p: p.update(target="macos-arm64")),
            ("wrong revision", lambda p: p.update(candidate_revision="f"*40)),
            ("old compiler", lambda p: p["interface"].update(compiler_version="0.21.0-1")),
            ("old epoch", lambda p: p["interface"].update(language_epoch="0.21")),
            ("wrong script", lambda p: p.update(control_script_sha256="0"*64)),
            ("changed sample", lambda p: p["examples"].update({"main.tk":"0"*64})),
            ("changed slots", lambda p: p["slots"].reverse()),
            ("missing command", lambda p: p["receipts"].pop()),
            ("boolean exit", lambda p: p["receipts"][0].update(exit_code=False)),
            ("forged tool", lambda p: p["receipts"][0].update(argv=["/bin/echo","0.22.0"])),
        ]
        for name, changes in (
                ("O2-hidden-run", {"input_sha256":"0"*64}),
                ("O0-hidden-check", {"source_hidden":False}),
                ("O0-hidden-link", {"interface_sha256":"0"*64}),
                ("O2-hidden-object", {"provider_sha256":"0"*64}),
                ("return-ir", {"artifacts_absent":False}),
                ("permission-check", {"diagnostic":"E0901"}),
                ("evidence", {"stdout":"{}", "stdout_sha256":digest("{}")}),
                ("format-2", {"stdout_sha256":"1"*64}),
                ("convergence", {"stdout":"pass", "stdout_sha256":digest("pass")})):
            mutations.append((name, lambda p, n=name, c=changes:
                              next(r for r in p["receipts"] if r["name"]==n).update(c)))
        for name, mutate in mutations:
            bad = copy.deepcopy(data)
            mutate(bad)
            stage["counts"]["candidate_022"] = bad
            self.assertTrue(qualification.report_errors(gate, cases.SHA, TAG), name)

    def test_hidden_inputs_follow_the_command_directory(self):
        target = policy.CORE[0]
        data = proof(target)
        self.assertEqual(policy.candidate_022_receipt_errors(data, cases.SHA, TAG, target), [])
        for row in data["receipts"]:
            if not row.get("source_hidden"):
                continue
            for key in ("source_hidden", "interface_sha256", "provider_sha256"):
                original = row.pop(key)
                with self.subTest(command=row["name"], missing=key):
                    self.assertTrue(policy.candidate_022_receipt_errors(data, cases.SHA, TAG, target))
                row[key] = False if key == "source_hidden" else digest("other provider")
                with self.subTest(command=row["name"], changed=key):
                    self.assertTrue(policy.candidate_022_receipt_errors(data, cases.SHA, TAG, target))
                row[key] = original

    def test_summary_and_replay_are_both_required(self):
        old = cases.TAG
        cases.TAG = TAG
        try:
            with tempfile.TemporaryDirectory() as tmp:
                args, documents = cases.fixture(Path(tmp))
                for row in documents["summary"]["reports"] + documents["replay"]["receipts"]:
                    row["candidate_022"] = proof(row["target"])
                cases.dump(args.qualification_summary, documents["summary"])
                cases.dump(args.replay_receipt, documents["replay"])
                self.assertEqual(len(draft.validate(args)), 3)
                self.assertEqual(promotion.validate(args), [])
                replay = documents["replay"]["receipts"][1]
                replay["candidate_022"]["tools"]["tokac"] = "0"*64
                cases.dump(args.replay_receipt, documents["replay"])
                self.assertTrue(promotion.validate(args))
                replay.pop("candidate_022")
                cases.dump(args.replay_receipt, documents["replay"])
                self.assertTrue(promotion.validate(args))
                documents["summary"]["reports"][0].pop("candidate_022")
                cases.dump(args.qualification_summary, documents["summary"])
                with self.assertRaises(ValueError):
                    draft.validate(args)
        finally:
            cases.TAG = old


if __name__ == "__main__":
    unittest.main()
