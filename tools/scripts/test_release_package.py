#!/usr/bin/env python3

import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import tarfile
import uuid


ROOT = Path(__file__).resolve().parents[2]


def run(command, cwd, env):
    result = subprocess.run(
        command,
        cwd=str(cwd),
        env=env,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    if result.returncode != 0:
        sys.stderr.write(result.stdout)
        sys.stderr.write(result.stderr)
        raise RuntimeError("command failed: " + " ".join(command))
    return result.stdout + result.stderr


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("archive")
    parser.add_argument("--version")
    parser.add_argument("--target", default=None)
    parser.add_argument("--controls-output",type=Path)
    args = parser.parse_args()

    archive = Path(args.archive).resolve()
    if not archive.is_file():
        raise SystemExit("release archive not found: %s" % archive)

    package_script = (ROOT / "tools/scripts/package_release.sh").read_text(encoding="utf-8")
    if "tools/scripts/test_pass.py --prepare-runtime-only" not in package_script or \
            "lib/sys/toka_rt.o" not in package_script or "lib/sys/llvm_shim.o" not in package_script:
        raise SystemExit("release package script must explicitly prepare SDK runtime objects")

    checks = ["runtime-object-preflight"]
    with tempfile.TemporaryDirectory(prefix="toka-package-smoke-") as temp:
        root = Path(temp)
        with tarfile.open(str(archive), "r:gz") as package:
            package.extractall(str(root))
        all_entries = list(root.iterdir())
        if len(all_entries) != 1 or not all_entries[0].is_dir():
            raise SystemExit("archive root is ambiguous: must contain exactly one directory and no other files")
        package_root = all_entries[0]
        generated_python = list(package_root.rglob("__pycache__")) + list(package_root.rglob("*.pyc"))
        if generated_python:
            raise SystemExit("release archive contains generated Python cache files")
        checks.append("no-python-cache")
        suffix = ".exe" if sys.platform == "win32" else ""
        required = ("tokac", "toka", "tokafmt", "tokalsp")
        for name in required:
            binary = package_root / "bin" / (name + suffix)
            if not binary.is_file():
                raise SystemExit("missing packaged binary: %s" % binary.name)
            checks.append("binary:" + name)

        for name in ("toka_package.py", "toka_safe_extract.py",
                     "semantic_diff_preview.py", "toka_test.py", "toka_test_process.py", "toka_test_report.py"):
            helper = package_root / "lib" / "toolchain" / name
            if not helper.is_file():
                raise SystemExit("missing packaged package helper: %s" % name)
            checks.append("package-helper:" + name)

        completion_card = package_root / "docs" / "ai_completion_card.md"
        if not completion_card.is_file() or "# Toka AI Completion Card" not in \
                completion_card.read_text(encoding="utf-8"):
            raise SystemExit("missing or invalid packaged AI completion card")
        checks.append("ai-completion-card")

        env = os.environ.copy()
        env["TOKA_LIB"] = str(package_root / "lib")
        env["PATH"] = str(package_root / "bin") + os.pathsep + env.get("PATH", "")
        tokac = package_root / "bin" / ("tokac" + suffix)
        toka = package_root / "bin" / ("toka" + suffix)
        tokac_version = run([str(tokac), "--version"], root, env)
        expected_version = args.version[1:] if args.version and args.version.startswith("v") else args.version
        if expected_version and expected_version not in tokac_version:
            raise SystemExit("packaged tokac version mismatch: " + tokac_version.strip())
        checks.append("tokac-version")
        toka_version = run([str(toka), "--version"], root, env)
        if expected_version and expected_version not in toka_version:
            raise SystemExit("packaged toka version mismatch: " + toka_version.strip())
        checks.append("toka-version")

        direct = root / "direct.tk"
        direct.write_text("fn main() -> i32 { return 0 }\n", encoding="utf-8")
        direct_exe = root / ("direct" + suffix)
        run([str(tokac), str(direct), "-o", str(direct_exe)], root, env)
        run([str(direct_exe)], root, env)
        checks.append("tokac-compile-run")

        resource_case_source = ROOT / "tests/semantics/tki_replay/cases" / \
            "runtime_002_webhook_resource_graph"
        if not (resource_case_source / "lib.tk").is_file() or \
                not (resource_case_source / "pass_resource_graph.tk").is_file():
            raise SystemExit("missing source-less resource graph fixture")
        resource_case = root / "source-less-resource-graph"
        shutil.copytree(resource_case_source, resource_case)
        resource_library = resource_case / "lib.tk"
        resource_object = resource_case / "lib.o"
        run([str(tokac), "-c", str(resource_library), "-o", str(resource_object)],
            resource_case, env)
        resource_library.rename(resource_case / "lib-source-hidden.tk")
        resource_exe = resource_case / ("resource-graph" + suffix)
        run([str(tokac), str(resource_case / "pass_resource_graph.tk"),
             str(resource_object), "-o", str(resource_exe)], resource_case, env)
        run([str(resource_exe)], resource_case, env)
        checks.append("source-less-resource-graph")

        if sys.platform in ("darwin", "linux"):
            temp_file_fixture = ROOT / "tests/fixtures/release_temp_file_lifecycle.tk"
            if not temp_file_fixture.is_file():
                raise SystemExit("missing POSIX temporary-file fixture")
            temp_file_source = root / "temp-file-lifecycle.tk"
            shutil.copy2(temp_file_fixture, temp_file_source)
            temp_file_exe = root / ("temp-file-lifecycle" + suffix)
            run([str(tokac), str(temp_file_source), "-o", str(temp_file_exe)], root, env)
            run([str(temp_file_exe)], root, env)
            checks.append("posix-temp-file-lifecycle")

        run([str(toka), "new", "smoke_app"], root, env)
        output = run([str(toka), "run"], root / "smoke_app", env)
        if "Hello, Toka!" not in output:
            raise SystemExit("packaged toka run did not produce expected output")
        checks.append("toka-new-run")

        preview_base = root / "preview_base.tk"
        preview_candidate = root / "preview_candidate.tk"
        preview_base.write_text(
            "pub fn value() -> i32 { return 1 }\n",
            encoding="utf-8",
        )
        preview_candidate.write_text(
            "pub fn value(value#: i32) -> i32 {\n"
            "    value = value + 1\n"
            "    return value\n"
            "}\n",
            encoding="utf-8",
        )
        preview = run([str(toka), "preview", "--base", preview_base,
                       "--candidate", preview_candidate], root, env)
        try:
            preview_document = json.loads(preview)
        except json.JSONDecodeError as error:
            raise SystemExit("packaged toka preview did not emit JSON") from error
        if preview_document.get("schema") != "toka.semantic-diff-preview" or \
                preview_document.get("version") != 1:
            raise SystemExit("packaged toka preview schema changed")
        checks.append("toka-preview")

        dependency = root / "local dependency"
        dependency_module = dependency / "lib" / "dep" / "mod.tk"
        dependency_module.parent.mkdir(parents=True)
        (dependency / "package.tk").write_text(
            'pub const PACKAGE = (name = "dep", version = "1.0.0", dependencies = ())\n',
            encoding="utf-8",
        )
        dependency_module.write_text("pub fn value() -> i32 { return 1 }\n", encoding="utf-8")
        package_project = root / "package-project"
        package_project.mkdir()
        (package_project / "package.tk").write_text(
            'pub const PACKAGE = (name = "root", version = "1.0.0", dependencies = (dep = %s,))\n'
            % json.dumps(str(dependency)),
            encoding="utf-8",
        )
        run([str(toka), "fetch"], package_project, env)
        lock = package_project / "package.lock"
        if not lock.read_text(encoding="utf-8").startswith("toka-lock-v1\n"):
            raise SystemExit("packaged toka did not create a v1 lock")
        offline_env = env.copy()
        offline_env["TOKA_OFFLINE"] = "1"
        run([str(toka), "fetch"], package_project, offline_env)
        run([str(toka), "rm", "dep"], package_project, env)
        checks.append("toka-package-lock-offline-remove")

        candidate_013 = None
        if args.version and args.version.startswith('v0.13.'):
            descriptor=json.loads((package_root/'sdk.json').read_text())
            command=[sys.executable,str(ROOT/'tools/scripts/test_0_13_candidate.py'),'--sdk',str(package_root),'--revision',descriptor['candidate_revision'],'--version',args.version,'--output',str(args.controls_output or archive.parent/('candidate-controls-'+uuid.uuid4().hex))]
            run(command,root,env)
            candidate_013=json.loads((Path(command[-1])/'result.json').read_text())
            checks.append('0.13-installed-candidate-controls')

        r3_r5 = None
        if args.version and args.version.startswith('v0.13.') and args.version != 'v0.13.0':
            descriptor=json.loads((package_root/'sdk.json').read_text())
            r3_r5_out = str((Path(args.controls_output).parent / 'candidate-r3-r5-installed') if args.controls_output else archive.parent/('r3-r5-controls-'+uuid.uuid4().hex))
            command=[sys.executable,str(ROOT/'tools/scripts/test_r3_r5_installed.py'),'--sdk',str(package_root),'--revision',descriptor['candidate_revision'],'--version',args.version,'--output',r3_r5_out]
            run(command,root,env)
            r3_r5=json.loads((Path(r3_r5_out)/'r3_r5_receipt.json').read_text())
            checks.append('0.13.1-r3-r5-installed-controls')

        candidate_014 = None
        if args.version and args.version.startswith('v0.14.'):
            descriptor=json.loads((package_root/'sdk.json').read_text())
            output_dir = str(args.controls_output or archive.parent/('candidate-controls-'+uuid.uuid4().hex))
            command=[sys.executable,str(ROOT/'tools/scripts/test_0_14_candidate.py'),'--sdk',str(package_root),'--revision',descriptor['candidate_revision'],'--version',args.version,'--output',output_dir]
            target = args.target
            if not target and package_root.name.startswith(f"toka-{args.version}-"):
                target = package_root.name[len(f"toka-{args.version}-"):]
            if target:
                command.extend(['--target', target])
            run(command,root,env)
            candidate_014=json.loads((Path(output_dir)/'result.json').read_text())
            checks.append('0.14-installed-candidate-controls')

        candidate_015 = None
        if args.version and args.version.startswith('v0.15.'):
            descriptor=json.loads((package_root/'sdk.json').read_text())
            output_dir = str(args.controls_output or archive.parent/('candidate-controls-'+uuid.uuid4().hex))
            command=[sys.executable,str(ROOT/'tools/scripts/test_0_15_candidate.py'),'--sdk',str(package_root),'--revision',descriptor['candidate_revision'],'--version',args.version,'--output',output_dir]
            target = args.target
            if not target and package_root.name.startswith(f"toka-{args.version}-"):
                target = package_root.name[len(f"toka-{args.version}-"):]
            if target:
                command.extend(['--target', target])
            run(command,root,env)
            candidate_015=json.loads((Path(output_dir)/'result.json').read_text())
            checks.append('0.15-installed-candidate-controls')

        candidate_016 = None
        if args.version and args.version.startswith('v0.16.'):
            descriptor=json.loads((package_root/'sdk.json').read_text())
            output_dir = str(args.controls_output or archive.parent/('candidate-controls-'+uuid.uuid4().hex))
            command=[sys.executable,str(ROOT/'tools/scripts/test_0_16_candidate.py'),'--sdk',str(package_root),'--revision',descriptor['candidate_revision'],'--version',args.version,'--output',output_dir]
            target = args.target
            if not target and package_root.name.startswith(f"toka-{args.version}-"):
                target = package_root.name[len(f"toka-{args.version}-"):]
            if target:
                command.extend(['--target', target])
            run(command,root,env)
            candidate_016=json.loads((Path(output_dir)/'result.json').read_text())
            checks.append('0.16-installed-candidate-controls')

        candidate_017 = None
        if args.version and args.version.startswith('v0.17.'):
            descriptor=json.loads((package_root/'sdk.json').read_text())
            output_dir = str(args.controls_output or archive.parent/('candidate-controls-'+uuid.uuid4().hex))
            command=[sys.executable,str(ROOT/'tools/scripts/test_0_17_candidate.py'),'--sdk',str(package_root),'--revision',descriptor['candidate_revision'],'--version',args.version,'--output',output_dir]
            target = args.target
            if not target and package_root.name.startswith(f"toka-{args.version}-"):
                target = package_root.name[len(f"toka-{args.version}-"):]
            if target:
                command.extend(['--target', target])
            run(command,root,env)
            candidate_017=json.loads((Path(output_dir)/'result.json').read_text())
            checks.append('0.17-installed-candidate-controls')

        candidate_018 = None
        if args.version and args.version.startswith('v0.18.'):
            descriptor=json.loads((package_root/'sdk.json').read_text())
            output_dir = str(args.controls_output or archive.parent/('candidate-controls-'+uuid.uuid4().hex))
            command=[sys.executable,str(ROOT/'tools/scripts/test_0_18_candidate.py'),'--sdk',str(package_root),'--revision',descriptor['candidate_revision'],'--version',args.version,'--output',output_dir]
            target = args.target
            if not target and package_root.name.startswith(f"toka-{args.version}-"):
                target = package_root.name[len(f"toka-{args.version}-"):]
            if target:
                command.extend(['--target', target])
            run(command,root,env)
            candidate_018=json.loads((Path(output_dir)/'result.json').read_text())
            checks.append('0.18-installed-candidate-controls')

        candidate_019 = None
        if args.version and args.version.startswith('v0.19.'):
            descriptor=json.loads((package_root/'sdk.json').read_text())
            output_dir = str(args.controls_output or archive.parent/('candidate-controls-'+uuid.uuid4().hex))
            command=[sys.executable,str(ROOT/'tools/scripts/test_0_19_candidate.py'),'--sdk',str(package_root),'--revision',descriptor['candidate_revision'],'--version',args.version,'--output',output_dir]
            target = args.target
            if not target and package_root.name.startswith(f"toka-{args.version}-"):
                target = package_root.name[len(f"toka-{args.version}-"):]
            if target:
                command.extend(['--target', target])
            run(command,root,env)
            candidate_019=json.loads((Path(output_dir)/'result.json').read_text())
            checks.append('0.19-installed-candidate-controls')

        candidate_020 = None
        if args.version and args.version.startswith('v0.20.'):
            descriptor=json.loads((package_root/'sdk.json').read_text())
            output_dir = str(args.controls_output or archive.parent/('candidate-controls-'+uuid.uuid4().hex))
            command=[sys.executable,str(ROOT/'tools/scripts/test_0_20_candidate.py'),'--sdk',str(package_root),'--revision',descriptor['candidate_revision'],'--version',args.version,'--output',output_dir]
            target = args.target
            if not target and package_root.name.startswith(f"toka-{args.version}-"):
                target = package_root.name[len(f"toka-{args.version}-"):]
            if target:
                command.extend(['--target', target])
            run(command,root,env)
            candidate_020=json.loads((Path(output_dir)/'result.json').read_text())
            checks.append('0.20-installed-candidate-controls')

        candidate_021 = None
        if args.version and args.version.startswith('v0.21.'):
            descriptor=json.loads((package_root/'sdk.json').read_text())
            output_dir = str(args.controls_output or archive.parent/('candidate-controls-'+uuid.uuid4().hex))
            command=[sys.executable,str(ROOT/'tools/scripts/test_0_21_candidate.py'),'--sdk',str(package_root),'--revision',descriptor['candidate_revision'],'--version',args.version,'--output',output_dir]
            target = args.target
            if not target and package_root.name.startswith(f"toka-{args.version}-"):
                target = package_root.name[len(f"toka-{args.version}-"):]
            if target:
                command.extend(['--target', target])
            run(command,root,env)
            candidate_021=json.loads((Path(output_dir)/'result.json').read_text())
            checks.append('0.21-installed-candidate-controls')

        candidate_022 = None
        if args.version and args.version.startswith('v0.22.'):
            descriptor=json.loads((package_root/'sdk.json').read_text())
            output_dir = str(args.controls_output or archive.parent/('candidate-controls-'+uuid.uuid4().hex))
            command=[sys.executable,str(ROOT/'tools/scripts/test_0_22_candidate.py'),'--sdk',str(package_root),'--revision',descriptor['candidate_revision'],'--version',args.version,'--output',output_dir]
            target = args.target
            if not target and package_root.name.startswith(f"toka-{args.version}-"):
                target = package_root.name[len(f"toka-{args.version}-"):]
            if target:
                command.extend(['--target', target])
            run(command,root,env)
            candidate_022=json.loads((Path(output_dir)/'result.json').read_text())
            checks.append('0.22-installed-candidate-controls')

    print(json.dumps({
        **({"candidate_013": candidate_013} if candidate_013 is not None else {}),
        **({"candidate_014": candidate_014} if candidate_014 is not None else {}),
        **({"candidate_015": candidate_015} if candidate_015 is not None else {}),
        **({"candidate_016": candidate_016} if candidate_016 is not None else {}),
        **({"candidate_017": candidate_017} if candidate_017 is not None else {}),
        **({"candidate_018": candidate_018} if candidate_018 is not None else {}),
        **({"candidate_019": candidate_019} if candidate_019 is not None else {}),
        **({"candidate_020": candidate_020} if candidate_020 is not None else {}),
        **({"candidate_021": candidate_021} if candidate_021 is not None else {}),
        **({"candidate_022": candidate_022} if candidate_022 is not None else {}),
        **({"r3_r5": r3_r5} if r3_r5 is not None else {}),
        "checks": checks,
        "count": len(checks),
        "result": "pass",
        "schema": "toka.release-package-smoke",
        "version": 1,
    }, sort_keys=True, separators=(",", ":")))


if __name__ == "__main__":
    main()
