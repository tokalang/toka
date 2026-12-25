#!/usr/bin/env python3
"""V01-V12 policy controls; synthetic receipts never claim an SDK release passed."""
import argparse,copy,hashlib,json,os,subprocess,sys,tempfile,unittest,zipfile
from pathlib import Path
import release_platform_policy as policy
import verify_qualified_draft as draft
import verify_release_promotion as promote
from test_release_workflow import report,cancellation_receipt

ROOT=Path(__file__).resolve().parents[2];SHA='a'*40;TAG='v0.12.0'


def dump(path,value):path.write_text(json.dumps(value))


def basic(digest):
    fields=['package','basic_dep','path','/controlled/basic-dependency','/controlled/basic-dependency','-',policy.dependency_digest(),'-']
    node='pkg-v1-'+hashlib.sha256('\0'.join(('toka.package-node.v1',*fields[2:7],'')).encode()).hexdigest();lock=hashlib.sha256(('toka-lock-v1\n'+'\t'.join(fields)+'\n').encode()).hexdigest()
    dep={'lock_entry':fields,'package_node_id':node,'lock_sha256_before':lock,'lock_sha256_after':lock,'used_by':['build','run','test_pass','test_fail','test_timeout']}
    checks=[]
    for name in policy.CHECKS:
        row={'name':name,'result':'pass','exit_code':1 if name in ('test_fail','test_timeout') else 0}
        if name.startswith('test_'):
            phase={'state':'completed','exit_code':0,'signal':None,'os_error':None,'process':{'leader_pid':100}}
            running=dict(phase,exit_code=7 if name=='test_fail' else 0)
            if name=='test_timeout':running.update(state='aborted',exit_code=None,signal=15);row.update(trigger='timeout',cleanup='confirmed')
            row['facts']={'schema':'toka.test-report','version':1,'finalized':True,'report_exit_code':row['exit_code'],'report_result':'passed' if name=='test_pass' else 'failed','summary':{'total':1,'passed':1 if name=='test_pass' else 0,'failed':0 if name=='test_pass' else 1,'infrastructure_error':0,'interrupted':0,'not_run':0},'test_count':1,'test_id':'tests/basic_test.tk','test_result':{'test_pass':'passed','test_fail':'run_failed','test_timeout':'timed_out'}[name],'compile_link':phase,'run':running,'trigger':'timeout' if name=='test_timeout' else 'none','cleanup':{'status':'confirmed','leader_reaped':True,'group_absent':True,'output_complete':True},'lock_sha256':lock,'dependency_nodes':[{'alias':'basic_dep','package_node_id':node,**dict(zip(('kind','locator','resolved','archive_sha256','content_sha256'),fields[2:7]))}]}
        checks.append(row)
    return {'schema':'toka.sdk-basic-validation','version':1,'policy_id':policy.policy_id(TAG),'candidate_revision':SHA,'version_label':TAG,'source_dirty':False,'target':'macos-x64','source_run_id':21,'source_run_attempt':2,'archive_sha256':digest,'result':'pass','dependencies':dep,
            'sdk_identity':{'preview_composition':False,'version_label':TAG,'candidate_revision':SHA,'tools':{name:{'version':TAG.removeprefix('v'),'exit_code':0,'sha256':'1'*64,'stdout_sha256':'2'*64,'stderr_sha256':'3'*64} for name in policy.TOOLS}},'checks':checks}


def valid_r3_r5(revision, label, target):
    checks = []
    receipts = []
    for name in policy.R3_R5_NEGATIVE_TEST_NAMES:
        diag = policy.R3_R5_EXPECTED_DIAGNOSTICS[name]
        checks.append({'name': 'neg-%s-check_only' % name, 'mode': 'check_only', 'result': 'pass', 'diagnostic': diag})
        checks.append({'name': 'neg-%s-object' % name, 'mode': 'object', 'result': 'pass', 'diagnostic': diag, 'artifact_absent': True})
        checks.append({'name': 'neg-%s-ir' % name, 'mode': 'ir', 'result': 'pass', 'diagnostic': diag, 'artifact_absent': True})
        receipts.append({'name': 'neg-%s-check_only' % name, 'argv': ['/sdk/bin/tokac', '--check-only', '/fixtures/' + name + '.tk'], 'exit_code': 1, 'signal': None, 'cwd': '/tmp', 'execution_ms': 10.0})
        receipts.append({'name': 'neg-%s-object' % name, 'argv': ['/sdk/bin/tokac', '-c', '/fixtures/' + name + '.tk', '-o', '/tmp/test-' + name + '.o'], 'exit_code': 1, 'signal': None, 'cwd': '/tmp', 'execution_ms': 10.0})
        receipts.append({'name': 'neg-%s-ir' % name, 'argv': ['/sdk/bin/tokac', '--emit-llvm', '/fixtures/' + name + '.tk', '-o', '/tmp/test-' + name + '.ll'], 'exit_code': 1, 'signal': None, 'cwd': '/tmp', 'execution_ms': 10.0})
    for name in policy.R3_R5_POSITIVE_TEST_NAMES:
        checks.append({'name': 'pos-%s-run' % name, 'result': 'pass', 'exit_code': 0})
        receipts.append({'name': 'pos-%s-compile' % name, 'argv': ['/sdk/bin/tokac', '/fixtures/' + name + '.tk', '-o', '/tmp/pos-' + name + '.bin'], 'exit_code': 0, 'signal': None, 'cwd': '/tmp', 'execution_ms': 10.0})
        receipts.append({'name': 'pos-%s-run' % name, 'argv': ['/tmp/pos-' + name + '.bin'], 'exit_code': 0, 'signal': None, 'cwd': '/tmp', 'execution_ms': 10.0})

    ctrl_sha = policy.expected_r3_r5_script_sha256() or 'a'*64
    return {
        'schema': 'toka.r3-r5-installed-controls',
        'version': 1,
        'result': 'pass',
        'candidate_revision': revision,
        'version_label': label,
        'target': target,
        'sdk_root': '/installed/sdk',
        'fixtures_digest': policy.EXPECTED_R3_R5_FIXTURES_DIGEST,
        'control_script_name': 'test_r3_r5_installed.py',
        'control_script_sha256': ctrl_sha,
        'counts': {
            'total_checks': 22,
            'negative_checks': 18,
            'positive_checks': 4,
            'passed': 22,
            'failed': 0,
        },
        'checks': checks,
        'receipts': receipts,
    }


def valid_candidate_014(revision, label, target=None):
    if target is None:
        target = 'linux-x64'
    ver = label.removeprefix('v')
    receipts = []
    for name in ('tokac', 'toka', 'tokafmt', 'tokalsp'):
        receipts.append({
            'name': 'version-' + name,
            'argv': ['/sdk/bin/' + name, '--version'],
            'exit_code': 0, 'signal': None, 'cwd': '/tmp', 'execution_ms': 5.0,
            'termination': None, 'error': None, 'result': 'pass',
            'stdout': f'{name} version {ver}\n', 'stderr': '',
        })
    receipts.extend([
        {'name': 'g1-lifecycle-compile', 'argv': ['/sdk/bin/tokac', '/fixtures/g1/g14_static_async_trait_lifecycle.tk', '-o', '/tmp/g1_lifecycle.bin'], 'exit_code': 0, 'signal': None, 'cwd': '/tmp', 'execution_ms': 10.0, 'termination': None, 'error': None, 'result': 'pass', 'stdout': '', 'stderr': ''},
        {'name': 'g1-lifecycle-run', 'argv': ['/tmp/g1_lifecycle.bin'], 'exit_code': 0, 'signal': None, 'cwd': '/tmp', 'execution_ms': 10.0, 'termination': None, 'error': None, 'result': 'pass', 'stdout': 'All 4 lifecycle branches passed successfully!\n', 'stderr': ''},
        {'name': 'g1-sourceless-compile-mod-a', 'argv': ['/sdk/bin/tokac', '-c', '/fixtures/g1/sourceless/mod_a.tk', '-o', '/tmp/mod_a.o'], 'exit_code': 0, 'signal': None, 'cwd': '/tmp', 'execution_ms': 10.0, 'termination': None, 'error': None, 'result': 'pass', 'stdout': '', 'stderr': ''},
        {'name': 'g1-sourceless-compile-mod-b', 'argv': ['/sdk/bin/tokac', '-c', '/fixtures/g1/sourceless/mod_b.tk', '-o', '/tmp/mod_b.o'], 'exit_code': 0, 'signal': None, 'cwd': '/tmp', 'execution_ms': 10.0, 'termination': None, 'error': None, 'result': 'pass', 'stdout': '', 'stderr': ''},
        {'name': 'g1-sourceless-compile-main', 'argv': ['/sdk/bin/tokac', '/fixtures/g1/sourceless/main.tk', '/tmp/mod_a.o', '/tmp/mod_b.o', '-o', '/tmp/sourceless_main.bin'], 'exit_code': 0, 'signal': None, 'cwd': '/tmp', 'execution_ms': 10.0, 'termination': None, 'error': None, 'result': 'pass', 'stdout': '', 'stderr': ''},
        {'name': 'g1-sourceless-run-main', 'argv': ['/tmp/sourceless_main.bin'], 'exit_code': 0, 'signal': None, 'cwd': '/tmp', 'execution_ms': 10.0, 'termination': None, 'error': None, 'result': 'pass', 'stdout': '', 'stderr': ''},
        {'name': 'g1-reject-dyn-trait', 'argv': ['/sdk/bin/tokac', '--check-only', '/fixtures/g1/fail/dyn_trait_async_param.tk'], 'exit_code': 1, 'signal': None, 'cwd': '/tmp', 'execution_ms': 10.0, 'termination': None, 'error': None, 'result': 'pass', 'diagnostic': 'E0617', 'stdout': '', 'stderr': 'error[E0617]: dynamic trait async parameter is not supported'},
        {'name': 'g1-reject-plain-self', 'argv': ['/sdk/bin/tokac', '--check-only', '/fixtures/g1/fail/trait_async_plain_self.tk'], 'exit_code': 1, 'signal': None, 'cwd': '/tmp', 'execution_ms': 10.0, 'termination': None, 'error': None, 'result': 'pass', 'diagnostic': 'E0618', 'stdout': '', 'stderr': 'error[E0618]: plain self in async trait method is not supported'},
    ])
    for case in policy.G2_014_CASES:
        receipts.append({'name': 'g2-compile-' + case, 'argv': ['/sdk/bin/tokac', f'/fixtures/g2/{case}.tk', '-o', f'/tmp/{case}.bin'], 'exit_code': 0, 'signal': None, 'cwd': '/tmp', 'execution_ms': 10.0, 'termination': None, 'error': None, 'result': 'pass', 'stdout': '', 'stderr': ''})
        out_msg = '\n'.join(policy.G2_EXPECTED_FACTS[case]) + '\n'
        receipts.append({'name': 'g2-run-' + case, 'argv': [f'/tmp/{case}.bin'], 'exit_code': 0, 'signal': None, 'cwd': '/tmp', 'execution_ms': 10.0, 'termination': None, 'error': None, 'result': 'pass', 'stdout': out_msg, 'stderr': ''})
    tag_files = {
        'lifecycle': 'g14_unwrap_propagation_lifecycle_test.tk',
        'aggregate': 'unwrap_aggregate_payload_test.tk',
        'tag255': 'enum_tag_255_valid_test.tk',
    }
    for tag in ('lifecycle', 'aggregate', 'tag255'):
        fix_name = tag_files[tag]
        receipts.append({'name': 'g3-compile-' + tag, 'argv': ['/sdk/bin/tokac', f'/fixtures/g3/pass/{fix_name}', '-o', f'/tmp/g3_{tag}.bin'], 'exit_code': 0, 'signal': None, 'cwd': '/tmp', 'execution_ms': 10.0, 'termination': None, 'error': None, 'result': 'pass', 'stdout': '', 'stderr': ''})
        out_msg = 'All 16 unwrap propagation lifecycle controls passed with zero TCB residue and exact-once drop!\n' if tag == 'lifecycle' else ('PASS\n' if tag == 'aggregate' else '')
        receipts.append({'name': 'g3-run-' + tag, 'argv': [f'/tmp/g3_{tag}.bin'], 'exit_code': 0, 'signal': None, 'cwd': '/tmp', 'execution_ms': 10.0, 'termination': None, 'error': None, 'result': 'pass', 'stdout': out_msg, 'stderr': ''})
    for case in policy.G3_014_NEG_CASES:
        receipts.append({'name': f'g3-neg-{case}-check', 'argv': ['/sdk/bin/tokac', '--check-only', f'/fixtures/g3/fail/{case}.tk'], 'exit_code': 1, 'signal': None, 'cwd': '/tmp', 'execution_ms': 10.0, 'termination': None, 'error': None, 'result': 'pass', 'diagnostic': 'E04512', 'stdout': '', 'stderr': 'error[E04512]: unwrap unsupported layout'})
        receipts.append({'name': f'g3-neg-{case}-object', 'argv': ['/sdk/bin/tokac', '-c', f'/fixtures/g3/fail/{case}.tk', '-o', f'/tmp/{case}.o'], 'exit_code': 1, 'signal': None, 'cwd': '/tmp', 'execution_ms': 10.0, 'termination': None, 'error': None, 'result': 'pass', 'diagnostic': 'E04512', 'artifact_absent': True, 'stdout': '', 'stderr': 'error[E04512]: unwrap unsupported layout'})
        receipts.append({'name': f'g3-neg-{case}-ir', 'argv': ['/sdk/bin/tokac', '--emit-llvm', f'/fixtures/g3/fail/{case}.tk', '-o', f'/tmp/{case}.ll'], 'exit_code': 1, 'signal': None, 'cwd': '/tmp', 'execution_ms': 10.0, 'termination': None, 'error': None, 'result': 'pass', 'diagnostic': 'E04512', 'artifact_absent': True, 'stdout': '', 'stderr': 'error[E04512]: unwrap unsupported layout'})
        receipts.append({'name': f'g3-neg-{case}-compile', 'argv': ['/sdk/bin/tokac', f'/fixtures/g3/fail/{case}.tk', '-o', f'/tmp/{case}.bin'], 'exit_code': 1, 'signal': None, 'cwd': '/tmp', 'execution_ms': 10.0, 'termination': None, 'error': None, 'result': 'pass', 'diagnostic': 'E04512', 'artifact_absent': True, 'stdout': '', 'stderr': 'error[E04512]: unwrap unsupported layout'})

    ctrl_sha = policy.expected_014_script_sha256() or 'b'*64
    return {
        'schema': 'toka.0.14-candidate-controls',
        'version': 1,
        'result': 'pass',
        'candidate_revision': revision,
        'version_label': label,
        'target': target,
        'build_testing': False,
        'groups': ['G1', 'G2', 'G3-unwrap'],
        'fixtures_digest': policy.EXPECTED_014_FIXTURES_DIGEST,
        'control_script_name': 'test_0_14_candidate.py',
        'control_script_sha256': ctrl_sha,
        'four_tool_versions': {
            'tokac': f'tokac {ver}',
            'toka': f'toka {ver}',
            'tokafmt': f'tokafmt {ver}',
            'tokalsp': f'tokalsp {ver}',
        },
        'counts': {
            'total_receipts': 74,
            'passed': 74,
            'failed': 0,
            'groups': {
                'version': 4,
                'G1': 8,
                'G2': 36,
                'G3-unwrap': 26,
            },
        },
        'receipts': receipts,
    }


def valid_candidate_015(revision, label, target=None):
    if target is None:
        target = 'linux-x64'
    ver = label.removeprefix('v')
    receipts = []
    # 1. Four tool versions
    for name in ('tokac', 'toka', 'tokafmt', 'tokalsp'):
        out_msg = f'{name} version {ver}\n'
        receipts.append({
            'name': 'version-' + name,
            'argv': ['/sdk/bin/' + name, '--version'],
            'cmd': ['/sdk/bin/' + name, '--version'],
            'cwd': '/tmp',
            'exit_code': 0, 'signal': None, 'termination': None, 'error': None,
            'result': 'pass', 'ok': True, 'execution_ms': 5.0,
            'stdout': out_msg, 'stderr': '',
            'stdout_sha256': hashlib.sha256(out_msg.encode('utf-8')).hexdigest(),
            'stderr_sha256': hashlib.sha256(b'').hexdigest(),
        })

    # 2. Positive cases (9 cases: compile + run = 18 receipts)
    for case in policy.POS_015_CASES:
        comp_out = f'/tmp/{case}_bin'
        receipts.append({
            'name': f'pos-{case}-compile',
            'argv': ['/sdk/bin/tokac', f'/fixtures/pass/{case}.tk', '-o', comp_out],
            'cmd': ['/sdk/bin/tokac', f'/fixtures/pass/{case}.tk', '-o', comp_out],
            'cwd': '/tmp',
            'exit_code': 0, 'signal': None, 'termination': None, 'error': None,
            'result': 'pass', 'ok': True, 'execution_ms': 10.0,
            'stdout': '', 'stderr': '',
            'stdout_sha256': hashlib.sha256(b'').hexdigest(),
            'stderr_sha256': hashlib.sha256(b'').hexdigest(),
        })
        run_out = ''
        receipts.append({
            'name': f'pos-{case}-run',
            'argv': [comp_out],
            'cmd': [comp_out],
            'cwd': '/tmp',
            'exit_code': 0, 'signal': None, 'termination': None, 'error': None,
            'result': 'pass', 'ok': True, 'execution_ms': 10.0,
            'stdout': run_out, 'stderr': '',
            'stdout_sha256': hashlib.sha256(run_out.encode('utf-8')).hexdigest(),
            'stderr_sha256': hashlib.sha256(b'').hexdigest(),
        })

    # TKI (3 receipts)
    receipts.append({
        'name': 'pos-tki-provider-compile',
        'argv': ['/sdk/bin/tokac', '/fixtures/sourceless/tki_provider.tk', '-c', '-o', '/tmp/provider.o'],
        'cmd': ['/sdk/bin/tokac', '/fixtures/sourceless/tki_provider.tk', '-c', '-o', '/tmp/provider.o'],
        'cwd': '/tmp',
        'exit_code': 0, 'signal': None, 'termination': None, 'error': None,
        'result': 'pass', 'ok': True, 'execution_ms': 10.0,
        'stdout': '', 'stderr': '',
        'stdout_sha256': hashlib.sha256(b'').hexdigest(),
        'stderr_sha256': hashlib.sha256(b'').hexdigest(),
    })
    receipts.append({
        'name': 'pos-tki-consumer-compile',
        'argv': ['/sdk/bin/tokac', '-I', '/tmp', '/fixtures/sourceless/tki_consumer.tk', '/tmp/provider.o', '-o', '/tmp/tki_bin'],
        'cmd': ['/sdk/bin/tokac', '-I', '/tmp', '/fixtures/sourceless/tki_consumer.tk', '/tmp/provider.o', '-o', '/tmp/tki_bin'],
        'cwd': '/tmp',
        'exit_code': 0, 'signal': None, 'termination': None, 'error': None,
        'result': 'pass', 'ok': True, 'execution_ms': 10.0,
        'stdout': '', 'stderr': '',
        'stdout_sha256': hashlib.sha256(b'').hexdigest(),
        'stderr_sha256': hashlib.sha256(b'').hexdigest(),
    })
    receipts.append({
        'name': 'pos-tki-consumer-run',
        'argv': ['/tmp/tki_bin'],
        'cmd': ['/tmp/tki_bin'],
        'cwd': '/tmp',
        'exit_code': 0, 'signal': None, 'termination': None, 'error': None,
        'result': 'pass', 'ok': True, 'execution_ms': 10.0,
        'stdout': '', 'stderr': '',
        'stdout_sha256': hashlib.sha256(b'').hexdigest(),
        'stderr_sha256': hashlib.sha256(b'').hexdigest(),
    })

    # Negative cases (13 receipts)
    for name, diag in policy.NEG_015_DIAGNOSTICS.items():
        err_msg = f'error[{diag}]: compile rejected\n'
        is_artifact_cmd = name in ('neg-async-direct-object', 'neg-async-direct-ir', 'neg-async-direct-compile')
        if name == 'neg-async-direct-object':
            cmd_args = ['/sdk/bin/tokac', '-c', '/fixtures/fail/async_recur_direct.tk', '-o', '/tmp/async_direct.o']
        elif name == 'neg-async-direct-ir':
            cmd_args = ['/sdk/bin/tokac', '--emit-llvm', '-c', '/fixtures/fail/async_recur_direct.tk', '-o', '/tmp/async_direct.ll']
        elif name == 'neg-async-direct-compile':
            cmd_args = ['/sdk/bin/tokac', '/fixtures/fail/async_recur_direct.tk', '-o', '/tmp/async_direct.bin']
        elif name == 'neg-async-direct-check':
            cmd_args = ['/sdk/bin/tokac', '--check-only', '/fixtures/fail/async_recur_direct.tk']
        elif name == 'neg-async_mutual-check':
            cmd_args = ['/sdk/bin/tokac', '--check-only', '/fixtures/fail/async_recur_mutual.tk']
        else:
            fix_name = name.removeprefix('neg-').removesuffix('-check')
            cmd_args = ['/sdk/bin/tokac', '--check-only', f'/fixtures/fail/{fix_name}.tk']

        rec = {
            'name': name,
            'argv': cmd_args,
            'cmd': cmd_args,
            'cwd': '/tmp',
            'exit_code': 1, 'signal': None, 'termination': None, 'error': None,
            'result': 'pass', 'ok': True, 'execution_ms': 10.0,
            'diagnostic': diag,
            'stdout': '', 'stderr': err_msg,
            'stdout_sha256': hashlib.sha256(b'').hexdigest(),
            'stderr_sha256': hashlib.sha256(err_msg.encode('utf-8')).hexdigest(),
        }
        if is_artifact_cmd:
            rec['artifact_absent'] = True
        receipts.append(rec)

    ctrl_sha = policy.expected_015_script_sha256() or 'b'*64
    return {
        'schema': 'toka.0.15-candidate-controls',
        'version': 1,
        'result': 'pass',
        'candidate_revision': revision,
        'version_label': label,
        'target': target,
        'build_testing': False,
        'groups': ['G-recursion'],
        'fixtures_digest': policy.EXPECTED_015_FIXTURES_DIGEST,
        'control_script_name': 'test_0_15_candidate.py',
        'control_script_sha256': ctrl_sha,
        'four_tool_versions': {
            'tokac': f'tokac {ver}',
            'toka': f'toka {ver}',
            'tokafmt': f'tokafmt {ver}',
            'tokalsp': f'tokalsp {ver}',
        },
        'SDK_root': '/sdk',
        'source_hidden_tki': {
            'provider_tki_sha256': hashlib.sha256(b'provider.tki').hexdigest(),
            'provider_object_sha256': hashlib.sha256(b'provider.o').hexdigest(),
            'consumed_tki_sha256': hashlib.sha256(b'provider.tki').hexdigest(),
            'consumed_object_sha256': hashlib.sha256(b'provider.o').hexdigest(),
            'missing_interface_rejected': True,
            'corrupt_interface_rejected': True,
            'missing_interface_command': {
                'argv': ['/sdk/bin/tokac', '-I', '/tmp/missing', '/tmp/missing/tki_consumer.tk', '/tmp/provider.o', '-o', '/tmp/missing/bad_bin'],
                'cmd': ['/sdk/bin/tokac', '-I', '/tmp/missing', '/tmp/missing/tki_consumer.tk', '/tmp/provider.o', '-o', '/tmp/missing/bad_bin'],
                'cwd': '/tmp/missing',
                'exit_code': 1,
                'signal': None,
                'termination': None,
                'error': None,
                'ok': True,
                'result': 'pass',
                'artifact_absent': True,
                'stdout': '',
                'stderr': 'error[E0901]: File I/O Error: Could not open file: provider\n',
                'stdout_sha256': hashlib.sha256(b'').hexdigest(),
                'stderr_sha256': hashlib.sha256(b'error[E0901]: File I/O Error: Could not open file: provider\n').hexdigest(),
                'execution_ms': 10.0,
                'elapsed_seconds': 0.01,
            },
            'corrupt_interface_command': {
                'argv': ['/sdk/bin/tokac', '-I', '/tmp/corrupt', '/tmp/corrupt/tki_consumer.tk', '/tmp/provider.o', '-o', '/tmp/corrupt/bad_bin'],
                'cmd': ['/sdk/bin/tokac', '-I', '/tmp/corrupt', '/tmp/corrupt/tki_consumer.tk', '/tmp/provider.o', '-o', '/tmp/corrupt/bad_bin'],
                'cwd': '/tmp/corrupt',
                'exit_code': 1,
                'signal': None,
                'termination': None,
                'error': None,
                'ok': True,
                'result': 'pass',
                'artifact_absent': True,
                'stdout': '',
                'stderr': 'error[E0901]: File I/O Error: Incompatible or stale interface file: provider.tki\n',
                'stdout_sha256': hashlib.sha256(b'').hexdigest(),
                'stderr_sha256': hashlib.sha256(b'error[E0901]: File I/O Error: Incompatible or stale interface file: provider.tki\n').hexdigest(),
                'execution_ms': 10.0,
                'elapsed_seconds': 0.01,
            },
            'consumer_result': 'pass',
            'provider_source_present': False,
        },
        'counts': {
            'total_receipts': 38,
            'passed': 38,
            'failed': 0,
            'groups': {
                'version': 4,
                'G-recursion-positive': 21,
                'G-recursion-negative': 13,
            },
        },
        'receipts': receipts,
    }


def valid_candidate_016(revision, label, target=None):
    if target is None:
        target = 'linux-x64'
    ver = label.removeprefix('v')
    receipts = []
    # 1. Four tool versions
    for name in ('tokac', 'toka', 'tokafmt', 'tokalsp'):
        out_msg = f'{name} version {ver}\n'
        receipts.append({
            'name': 'version-' + name,
            'argv': ['/sdk/bin/' + name, '--version'],
            'cmd': ['/sdk/bin/' + name, '--version'],
            'cwd': '/tmp',
            'exit_code': 0, 'signal': None, 'termination': None, 'error': None,
            'result': 'pass', 'ok': True, 'execution_ms': 5.0,
            'stdout': out_msg, 'stderr': '',
            'stdout_sha256': hashlib.sha256(out_msg.encode('utf-8')).hexdigest(),
            'stderr_sha256': hashlib.sha256(b'').hexdigest(),
        })

    # 2. Positive cases (6 cases: compile + run = 12 receipts)
    for case in policy.POS_016_CASES:
        comp_out = f'/tmp/{case}_bin'
        receipts.append({
            'name': f'pos-{case}-compile',
            'argv': ['/sdk/bin/tokac', f'/fixtures/pass/{case}.tk', '-o', comp_out],
            'cmd': ['/sdk/bin/tokac', f'/fixtures/pass/{case}.tk', '-o', comp_out],
            'cwd': '/tmp',
            'exit_code': 0, 'signal': None, 'termination': None, 'error': None,
            'result': 'pass', 'ok': True, 'execution_ms': 10.0,
            'stdout': '', 'stderr': '',
            'stdout_sha256': hashlib.sha256(b'').hexdigest(),
            'stderr_sha256': hashlib.sha256(b'').hexdigest(),
        })
        run_out = ''
        receipts.append({
            'name': f'pos-{case}-run',
            'argv': [comp_out],
            'cmd': [comp_out],
            'cwd': '/tmp',
            'exit_code': 0, 'signal': None, 'termination': None, 'error': None,
            'result': 'pass', 'ok': True, 'execution_ms': 10.0,
            'stdout': run_out, 'stderr': '',
            'stdout_sha256': hashlib.sha256(run_out.encode('utf-8')).hexdigest(),
            'stderr_sha256': hashlib.sha256(b'').hexdigest(),
        })

    # TKI (3 receipts)
    receipts.append({
        'name': 'pos-tki-provider-compile',
        'argv': ['/sdk/bin/tokac', '-c', '/fixtures/sourceless/scoped_provider.tk', '--emit-interface', '-o', '/tmp/provider.o'],
        'cmd': ['/sdk/bin/tokac', '-c', '/fixtures/sourceless/scoped_provider.tk', '--emit-interface', '-o', '/tmp/provider.o'],
        'cwd': '/tmp',
        'exit_code': 0, 'signal': None, 'termination': None, 'error': None,
        'result': 'pass', 'ok': True, 'execution_ms': 10.0,
        'stdout': '', 'stderr': '',
        'stdout_sha256': hashlib.sha256(b'').hexdigest(),
        'stderr_sha256': hashlib.sha256(b'').hexdigest(),
    })
    receipts.append({
        'name': 'pos-tki-consumer-compile',
        'argv': ['/sdk/bin/tokac', '-I', '/tmp', '/fixtures/sourceless/level_a_retained_body_consumer.tk', '/tmp/provider.o', '-o', '/tmp/tki_bin'],
        'cmd': ['/sdk/bin/tokac', '-I', '/tmp', '/fixtures/sourceless/level_a_retained_body_consumer.tk', '/tmp/provider.o', '-o', '/tmp/tki_bin'],
        'cwd': '/tmp',
        'exit_code': 0, 'signal': None, 'termination': None, 'error': None,
        'result': 'pass', 'ok': True, 'execution_ms': 10.0,
        'stdout': '', 'stderr': '',
        'stdout_sha256': hashlib.sha256(b'').hexdigest(),
        'stderr_sha256': hashlib.sha256(b'').hexdigest(),
    })
    receipts.append({
        'name': 'pos-tki-consumer-run',
        'argv': ['/tmp/tki_bin'],
        'cmd': ['/tmp/tki_bin'],
        'cwd': '/tmp',
        'exit_code': 0, 'signal': None, 'termination': None, 'error': None,
        'result': 'pass', 'ok': True, 'execution_ms': 10.0,
        'stdout': '', 'stderr': '',
        'stdout_sha256': hashlib.sha256(b'').hexdigest(),
        'stderr_sha256': hashlib.sha256(b'').hexdigest(),
    })

    # Negative cases (21 receipts)
    for name, diag in policy.NEG_016_DIAGNOSTICS.items():
        err_msg = f'error[{diag}]: compile rejected\n'
        is_artifact_cmd = name.endswith(('-object', '-ir', '-compile'))
        base = name.removeprefix('neg-')
        for suffix in ('-object', '-ir', '-compile', '-check'):
            if base.endswith(suffix):
                base = base[:-len(suffix)]
                break
        if name.endswith('-object'):
            cmd_args = ['/sdk/bin/tokac', '-c', f'/fixtures/fail/{base}.tk', '-o', f'/tmp/{base}.o']
        elif name.endswith('-ir'):
            cmd_args = ['/sdk/bin/tokac', '--emit-llvm', '-c', f'/fixtures/fail/{base}.tk', '-o', f'/tmp/{base}.ll']
        elif name.endswith('-compile'):
            cmd_args = ['/sdk/bin/tokac', f'/fixtures/fail/{base}.tk', '-o', f'/tmp/{base}.bin']
        else:
            cmd_args = ['/sdk/bin/tokac', '--check-only', f'/fixtures/fail/{base}.tk']

        rec = {
            'name': name,
            'argv': cmd_args,
            'cmd': cmd_args,
            'cwd': '/tmp',
            'exit_code': 1, 'signal': None, 'termination': None, 'error': None,
            'result': 'pass', 'ok': True, 'execution_ms': 10.0,
            'diagnostic': diag,
            'stdout': '', 'stderr': err_msg,
            'stdout_sha256': hashlib.sha256(b'').hexdigest(),
            'stderr_sha256': hashlib.sha256(err_msg.encode('utf-8')).hexdigest(),
        }
        if is_artifact_cmd:
            rec['artifact_absent'] = True
        receipts.append(rec)

    ctrl_sha = policy.expected_016_script_sha256() or 'c'*64
    p_tki_sha = hashlib.sha256(b'provider.tki').hexdigest()
    p_obj_sha = hashlib.sha256(b'provider.o').hexdigest()
    return {
        'schema': 'toka.0.16-candidate-controls',
        'version': 1,
        'result': 'pass',
        'candidate_revision': revision,
        'version_label': label,
        'target': target,
        'build_testing': False,
        'groups': ['G-scoped-tasks'],
        'fixtures_digest': policy.EXPECTED_016_FIXTURES_DIGEST,
        'control_script_name': 'test_0_16_candidate.py',
        'control_script_sha256': ctrl_sha,
        'four_tool_versions': {
            'tokac': f'tokac {ver}',
            'toka': f'toka {ver}',
            'tokafmt': f'tokafmt {ver}',
            'tokalsp': f'tokalsp {ver}',
        },
        'SDK_root': '/sdk',
        'source_hidden_tki': {
            'provider_tki_sha256': p_tki_sha,
            'provider_object_sha256': p_obj_sha,
            'consumed_tki_sha256': p_tki_sha,
            'consumed_object_sha256': p_obj_sha,
            'missing_interface_rejected': True,
            'corrupt_interface_rejected': True,
            'consumer_result': 'pass',
            'provider_source_present': False,
            'missing_interface_command': {
                'argv': ['/sdk/bin/tokac', '-I', '/tmp/missing', '/tmp/missing/consumer.tk', '/tmp/provider.o', '-o', '/tmp/missing/bad_bin'],
                'cmd': ['/sdk/bin/tokac', '-I', '/tmp/missing', '/tmp/missing/consumer.tk', '/tmp/provider.o', '-o', '/tmp/missing/bad_bin'],
                'cwd': '/tmp/missing',
                'exit_code': 1,
                'signal': None,
                'termination': None,
                'error': None,
                'result': 'pass',
                'ok': True,
                'artifact_absent': True,
                'execution_ms': 10.0,
                'stdout': '',
                'stderr': 'error[E0901]: File I/O Error: Could not open file: scoped_provider\n',
                'stdout_sha256': hashlib.sha256(b'').hexdigest(),
                'stderr_sha256': hashlib.sha256(b'error[E0901]: File I/O Error: Could not open file: scoped_provider\n').hexdigest(),
            },
            'corrupt_interface_command': {
                'argv': ['/sdk/bin/tokac', '-I', '/tmp/corrupt', '/tmp/corrupt/consumer.tk', '/tmp/provider.o', '-o', '/tmp/corrupt/bad_bin'],
                'cmd': ['/sdk/bin/tokac', '-I', '/tmp/corrupt', '/tmp/corrupt/consumer.tk', '/tmp/provider.o', '-o', '/tmp/corrupt/bad_bin'],
                'cwd': '/tmp/corrupt',
                'exit_code': 1,
                'signal': None,
                'termination': None,
                'error': None,
                'result': 'pass',
                'ok': True,
                'artifact_absent': True,
                'execution_ms': 10.0,
                'stdout': '',
                'stderr': 'error[E0901]: File I/O Error: Incompatible or stale interface file: /tmp/corrupt/scoped_provider.tki\n',
                'stdout_sha256': hashlib.sha256(b'').hexdigest(),
                'stderr_sha256': hashlib.sha256(b'error[E0901]: File I/O Error: Incompatible or stale interface file: /tmp/corrupt/scoped_provider.tki\n').hexdigest(),
            },
            'escape_negative_rejected': True,
            'escape_negative_commands': {
                'check': {
                    'name': 'source-hidden-escape-check',
                    'argv': ['/sdk/bin/tokac', '-I', '/tmp/escape', '--check-only', '/tmp/escape/escape.tk'],
                    'cmd': ['/sdk/bin/tokac', '-I', '/tmp/escape', '--check-only', '/tmp/escape/escape.tk'],
                    'cwd': '/tmp/escape', 'exit_code': 1, 'signal': None, 'termination': None, 'error': None,
                    'result': 'pass', 'ok': True, 'artifact_absent': True, 'execution_ms': 10.0,
                    'stdout': '', 'stderr': 'error[E0455]: Returning reference to local variable is unsafe\n',
                    'stdout_sha256': hashlib.sha256(b'').hexdigest(),
                    'stderr_sha256': hashlib.sha256(b'error[E0455]: Returning reference to local variable is unsafe\n').hexdigest(),
                },
                'object': {
                    'name': 'source-hidden-escape-object',
                    'argv': ['/sdk/bin/tokac', '-I', '/tmp/escape', '-c', '/tmp/escape/escape.tk', '-o', '/tmp/escape/escape.o'],
                    'cmd': ['/sdk/bin/tokac', '-I', '/tmp/escape', '-c', '/tmp/escape/escape.tk', '-o', '/tmp/escape/escape.o'],
                    'cwd': '/tmp/escape', 'exit_code': 1, 'signal': None, 'termination': None, 'error': None,
                    'result': 'pass', 'ok': True, 'artifact_absent': True, 'execution_ms': 10.0,
                    'stdout': '', 'stderr': 'error[E0455]: Returning reference to local variable is unsafe\n',
                    'stdout_sha256': hashlib.sha256(b'').hexdigest(),
                    'stderr_sha256': hashlib.sha256(b'error[E0455]: Returning reference to local variable is unsafe\n').hexdigest(),
                },
                'ir': {
                    'name': 'source-hidden-escape-ir',
                    'argv': ['/sdk/bin/tokac', '-I', '/tmp/escape', '--emit-llvm', '-c', '/tmp/escape/escape.tk', '-o', '/tmp/escape/escape.ll'],
                    'cmd': ['/sdk/bin/tokac', '-I', '/tmp/escape', '--emit-llvm', '-c', '/tmp/escape/escape.tk', '-o', '/tmp/escape/escape.ll'],
                    'cwd': '/tmp/escape', 'exit_code': 1, 'signal': None, 'termination': None, 'error': None,
                    'result': 'pass', 'ok': True, 'artifact_absent': True, 'execution_ms': 10.0,
                    'stdout': '', 'stderr': 'error[E0455]: Returning reference to local variable is unsafe\n',
                    'stdout_sha256': hashlib.sha256(b'').hexdigest(),
                    'stderr_sha256': hashlib.sha256(b'error[E0455]: Returning reference to local variable is unsafe\n').hexdigest(),
                },
                'compile': {
                    'name': 'source-hidden-escape-compile',
                    'argv': ['/sdk/bin/tokac', '-I', '/tmp/escape', '/tmp/escape/escape.tk', '/tmp/provider.o', '-o', '/tmp/escape/escape_bin'],
                    'cmd': ['/sdk/bin/tokac', '-I', '/tmp/escape', '/tmp/escape/escape.tk', '/tmp/provider.o', '-o', '/tmp/escape/escape_bin'],
                    'cwd': '/tmp/escape', 'exit_code': 1, 'signal': None, 'termination': None, 'error': None,
                    'result': 'pass', 'ok': True, 'artifact_absent': True, 'execution_ms': 10.0,
                    'stdout': '', 'stderr': 'error[E0455]: Returning reference to local variable is unsafe\n',
                    'stdout_sha256': hashlib.sha256(b'').hexdigest(),
                    'stderr_sha256': hashlib.sha256(b'error[E0455]: Returning reference to local variable is unsafe\n').hexdigest(),
                },
            },
        },
        'counts': {
            'total_receipts': 56,
            'passed': 56,
            'failed': 0,
            'groups': {
                'version': 4,
                'G-scoped-tasks-positive': 15,
                'G-scoped-tasks-negative': 37,
            },
        },
        'receipts': receipts,
    }


def valid_candidate_017(revision, label, target=None):
    if target is None:
        target = 'linux-x64'
    ver = label.removeprefix('v')
    receipts = []
    # 1. Four tool versions (4 receipts)
    for name in ('tokac', 'toka', 'tokafmt', 'tokalsp'):
        out_msg = f'{name} version {ver}\n'
        receipts.append({
            'name': 'version-' + name,
            'argv': ['/sdk/bin/' + name, '--version'],
            'cmd': ['/sdk/bin/' + name, '--version'],
            'cwd': '/tmp',
            'exit_code': 0, 'signal': None, 'termination': None, 'error': None,
            'result': 'pass', 'ok': True, 'execution_ms': 5.0,
            'stdout': out_msg, 'stderr': '',
            'stdout_sha256': hashlib.sha256(out_msg.encode('utf-8')).hexdigest(),
            'stderr_sha256': hashlib.sha256(b'').hexdigest(),
        })

    # 2. Positive cases (10 cases: compile + run = 20 receipts)
    for case in policy.POS_017_CASES:
        comp_out = f'/tmp/{case}_bin'
        receipts.append({
            'name': f'pos-{case}-compile',
            'argv': ['/sdk/bin/tokac', f'/fixtures/pass/{case}.tk', '-o', comp_out],
            'cmd': ['/sdk/bin/tokac', f'/fixtures/pass/{case}.tk', '-o', comp_out],
            'cwd': '/tmp',
            'exit_code': 0, 'signal': None, 'termination': None, 'error': None,
            'result': 'pass', 'ok': True, 'execution_ms': 10.0,
            'stdout': '', 'stderr': '',
            'stdout_sha256': hashlib.sha256(b'').hexdigest(),
            'stderr_sha256': hashlib.sha256(b'').hexdigest(),
        })
        run_out = ''
        receipts.append({
            'name': f'pos-{case}-run',
            'argv': [comp_out],
            'cmd': [comp_out],
            'cwd': '/tmp',
            'exit_code': 0, 'signal': None, 'termination': None, 'error': None,
            'result': 'pass', 'ok': True, 'execution_ms': 10.0,
            'stdout': run_out, 'stderr': '',
            'stdout_sha256': hashlib.sha256(run_out.encode('utf-8')).hexdigest(),
            'stderr_sha256': hashlib.sha256(b'').hexdigest(),
        })

    # TKI (3 receipts)
    receipts.append({
        'name': 'pos-tki-provider-compile',
        'argv': ['/sdk/bin/tokac', '-c', '/fixtures/sourceless/scoped_provider.tk', '--emit-interface', '-o', '/tmp/provider.o'],
        'cmd': ['/sdk/bin/tokac', '-c', '/fixtures/sourceless/scoped_provider.tk', '--emit-interface', '-o', '/tmp/provider.o'],
        'cwd': '/tmp',
        'exit_code': 0, 'signal': None, 'termination': None, 'error': None,
        'result': 'pass', 'ok': True, 'execution_ms': 10.0,
        'stdout': '', 'stderr': '',
        'stdout_sha256': hashlib.sha256(b'').hexdigest(),
        'stderr_sha256': hashlib.sha256(b'').hexdigest(),
    })
    receipts.append({
        'name': 'pos-tki-consumer-compile',
        'argv': ['/sdk/bin/tokac', '-I', '/tmp', '/fixtures/sourceless/level_a_retained_body_consumer.tk', '/tmp/provider.o', '-o', '/tmp/tki_bin'],
        'cmd': ['/sdk/bin/tokac', '-I', '/tmp', '/fixtures/sourceless/level_a_retained_body_consumer.tk', '/tmp/provider.o', '-o', '/tmp/tki_bin'],
        'cwd': '/tmp',
        'exit_code': 0, 'signal': None, 'termination': None, 'error': None,
        'result': 'pass', 'ok': True, 'execution_ms': 10.0,
        'stdout': '', 'stderr': '',
        'stdout_sha256': hashlib.sha256(b'').hexdigest(),
        'stderr_sha256': hashlib.sha256(b'').hexdigest(),
    })
    receipts.append({
        'name': 'pos-tki-consumer-run',
        'argv': ['/tmp/tki_bin'],
        'cmd': ['/tmp/tki_bin'],
        'cwd': '/tmp',
        'exit_code': 0, 'signal': None, 'termination': None, 'error': None,
        'result': 'pass', 'ok': True, 'execution_ms': 10.0,
        'stdout': '', 'stderr': '',
        'stdout_sha256': hashlib.sha256(b'').hexdigest(),
        'stderr_sha256': hashlib.sha256(b'').hexdigest(),
    })

    # Negative cases (58 receipts)
    for name, diag in policy.NEG_017_DIAGNOSTICS.items():
        err_msg = f'error[{diag}]: compile rejected\n'
        is_artifact_cmd = name.endswith(('-object', '-ir', '-compile'))
        base = name.removeprefix('neg-')
        for suffix in ('-object', '-ir', '-compile', '-check'):
            if base.endswith(suffix):
                base = base[:-len(suffix)]
                break
        if name.endswith('-object'):
            cmd_args = ['/sdk/bin/tokac', '-c', f'/fixtures/fail/{base}.tk', '-o', f'/tmp/{base}.o']
        elif name.endswith('-ir'):
            cmd_args = ['/sdk/bin/tokac', '--emit-llvm', '-c', f'/fixtures/fail/{base}.tk', '-o', f'/tmp/{base}.ll']
        elif name.endswith('-compile'):
            cmd_args = ['/sdk/bin/tokac', f'/fixtures/fail/{base}.tk', '-o', f'/tmp/{base}.bin']
        else:
            cmd_args = ['/sdk/bin/tokac', '--check-only', f'/fixtures/fail/{base}.tk']

        rec = {
            'name': name,
            'argv': cmd_args,
            'cmd': cmd_args,
            'cwd': '/tmp',
            'exit_code': 1, 'signal': None, 'termination': None, 'error': None,
            'result': 'pass', 'ok': True, 'execution_ms': 10.0,
            'diagnostic': diag,
            'stdout': '', 'stderr': err_msg,
            'stdout_sha256': hashlib.sha256(b'').hexdigest(),
            'stderr_sha256': hashlib.sha256(err_msg.encode('utf-8')).hexdigest(),
        }
        if is_artifact_cmd:
            rec['artifact_absent'] = True
        receipts.append(rec)

    ctrl_sha = policy.expected_017_script_sha256() or 'd'*64
    p_tki_sha = hashlib.sha256(b'provider.tki').hexdigest()
    p_obj_sha = hashlib.sha256(b'provider.o').hexdigest()
    return {
        'schema': 'toka.0.17-candidate-controls',
        'version': 1,
        'result': 'pass',
        'candidate_revision': revision,
        'version_label': label,
        'target': target,
        'build_testing': False,
        'groups': ['G-compositional-convergence'],
        'fixtures_digest': policy.EXPECTED_017_FIXTURES_DIGEST,
        'control_script_name': 'test_0_17_candidate.py',
        'control_script_sha256': ctrl_sha,
        'four_tool_versions': {
            'tokac': f'tokac {ver}',
            'toka': f'toka {ver}',
            'tokafmt': f'tokafmt {ver}',
            'tokalsp': f'tokalsp {ver}',
        },
        'SDK_root': '/sdk',
        'source_hidden_tki': {
            'provider_tki_sha256': p_tki_sha,
            'provider_object_sha256': p_obj_sha,
            'consumed_tki_sha256': p_tki_sha,
            'consumed_object_sha256': p_obj_sha,
            'missing_interface_rejected': True,
            'corrupt_interface_rejected': True,
            'consumer_result': 'pass',
            'provider_source_present': False,
            'missing_interface_command': {
                'argv': ['/sdk/bin/tokac', '-I', '/tmp/missing', '/tmp/missing/consumer.tk', '/tmp/provider.o', '-o', '/tmp/missing/bad_bin'],
                'cmd': ['/sdk/bin/tokac', '-I', '/tmp/missing', '/tmp/missing/consumer.tk', '/tmp/provider.o', '-o', '/tmp/missing/bad_bin'],
                'cwd': '/tmp/missing',
                'exit_code': 1,
                'signal': None,
                'termination': None,
                'error': None,
                'result': 'pass',
                'ok': True,
                'artifact_absent': True,
                'execution_ms': 10.0,
                'stdout': '',
                'stderr': 'error[E0901]: File I/O Error: Could not open file: scoped_provider\n',
                'stdout_sha256': hashlib.sha256(b'').hexdigest(),
                'stderr_sha256': hashlib.sha256(b'error[E0901]: File I/O Error: Could not open file: scoped_provider\n').hexdigest(),
            },
            'corrupt_interface_command': {
                'argv': ['/sdk/bin/tokac', '-I', '/tmp/corrupt', '/tmp/corrupt/consumer.tk', '/tmp/provider.o', '-o', '/tmp/corrupt/bad_bin'],
                'cmd': ['/sdk/bin/tokac', '-I', '/tmp/corrupt', '/tmp/corrupt/consumer.tk', '/tmp/provider.o', '-o', '/tmp/corrupt/bad_bin'],
                'cwd': '/tmp/corrupt',
                'exit_code': 1,
                'signal': None,
                'termination': None,
                'error': None,
                'result': 'pass',
                'ok': True,
                'artifact_absent': True,
                'execution_ms': 10.0,
                'stdout': '',
                'stderr': 'error[E0901]: File I/O Error: Incompatible or stale interface file: /tmp/corrupt/scoped_provider.tki\n',
                'stdout_sha256': hashlib.sha256(b'').hexdigest(),
                'stderr_sha256': hashlib.sha256(b'error[E0901]: File I/O Error: Incompatible or stale interface file: /tmp/corrupt/scoped_provider.tki\n').hexdigest(),
            },
            'escape_negative_rejected': True,
            'escape_negative_commands': {
                'check': {
                    'name': 'source-hidden-escape-check',
                    'argv': ['/sdk/bin/tokac', '-I', '/tmp/escape', '--check-only', '/tmp/escape/escape.tk'],
                    'cmd': ['/sdk/bin/tokac', '-I', '/tmp/escape', '--check-only', '/tmp/escape/escape.tk'],
                    'cwd': '/tmp/escape', 'exit_code': 1, 'signal': None, 'termination': None, 'error': None,
                    'result': 'pass', 'ok': True, 'artifact_absent': True, 'execution_ms': 10.0,
                    'stdout': '', 'stderr': 'error[E0455]: Returning reference to local variable is unsafe\n',
                    'stdout_sha256': hashlib.sha256(b'').hexdigest(),
                    'stderr_sha256': hashlib.sha256(b'error[E0455]: Returning reference to local variable is unsafe\n').hexdigest(),
                },
                'object': {
                    'name': 'source-hidden-escape-object',
                    'argv': ['/sdk/bin/tokac', '-I', '/tmp/escape', '-c', '/tmp/escape/escape.tk', '-o', '/tmp/escape/escape.o'],
                    'cmd': ['/sdk/bin/tokac', '-I', '/tmp/escape', '-c', '/tmp/escape/escape.tk', '-o', '/tmp/escape/escape.o'],
                    'cwd': '/tmp/escape', 'exit_code': 1, 'signal': None, 'termination': None, 'error': None,
                    'result': 'pass', 'ok': True, 'artifact_absent': True, 'execution_ms': 10.0,
                    'stdout': '', 'stderr': 'error[E0455]: Returning reference to local variable is unsafe\n',
                    'stdout_sha256': hashlib.sha256(b'').hexdigest(),
                    'stderr_sha256': hashlib.sha256(b'error[E0455]: Returning reference to local variable is unsafe\n').hexdigest(),
                },
                'ir': {
                    'name': 'source-hidden-escape-ir',
                    'argv': ['/sdk/bin/tokac', '-I', '/tmp/escape', '--emit-llvm', '-c', '/tmp/escape/escape.tk', '-o', '/tmp/escape/escape.ll'],
                    'cmd': ['/sdk/bin/tokac', '-I', '/tmp/escape', '--emit-llvm', '-c', '/tmp/escape/escape.tk', '-o', '/tmp/escape/escape.ll'],
                    'cwd': '/tmp/escape', 'exit_code': 1, 'signal': None, 'termination': None, 'error': None,
                    'result': 'pass', 'ok': True, 'artifact_absent': True, 'execution_ms': 10.0,
                    'stdout': '', 'stderr': 'error[E0455]: Returning reference to local variable is unsafe\n',
                    'stdout_sha256': hashlib.sha256(b'').hexdigest(),
                    'stderr_sha256': hashlib.sha256(b'error[E0455]: Returning reference to local variable is unsafe\n').hexdigest(),
                },
                'compile': {
                    'name': 'source-hidden-escape-compile',
                    'argv': ['/sdk/bin/tokac', '-I', '/tmp/escape', '/tmp/escape/escape.tk', '/tmp/provider.o', '-o', '/tmp/escape/escape_bin'],
                    'cmd': ['/sdk/bin/tokac', '-I', '/tmp/escape', '/tmp/escape/escape.tk', '/tmp/provider.o', '-o', '/tmp/escape/escape_bin'],
                    'cwd': '/tmp/escape', 'exit_code': 1, 'signal': None, 'termination': None, 'error': None,
                    'result': 'pass', 'ok': True, 'artifact_absent': True, 'execution_ms': 10.0,
                    'stdout': '', 'stderr': 'error[E0455]: Returning reference to local variable is unsafe\n',
                    'stdout_sha256': hashlib.sha256(b'').hexdigest(),
                    'stderr_sha256': hashlib.sha256(b'error[E0455]: Returning reference to local variable is unsafe\n').hexdigest(),
                },
            },
        },
        'counts': {
            'total_receipts': 85,
            'passed': 85,
            'failed': 0,
            'groups': {
                'version': 4,
                'G-compositional-convergence-positive': 23,
                'G-compositional-convergence-negative': 58,
            },
        },
        'receipts': receipts,
    }


def valid_candidate_018(revision, label, target):
    ver = label.removeprefix('v')
    ctrl_sha = policy.expected_018_script_sha256() or 'e'*64
    p_tki_sha = hashlib.sha256(b'provider.tki-bytes-018').hexdigest()
    p_obj_sha = hashlib.sha256(b'provider.o-bytes-018').hexdigest()

    receipts = []

    # 4 version receipts
    for tool in ('tokac', 'toka', 'tokafmt', 'tokalsp'):
        stdout = f'{tool} {ver}\n'
        receipts.append({
            'name': f'version-{tool}',
            'argv': [f'/sdk/bin/{tool}', '--version'],
            'cmd': [f'/sdk/bin/{tool}', '--version'],
            'cwd': '/sdk/work',
            'exit_code': 0,
            'stdout': stdout,
            'stderr': '',
            'stdout_sha256': hashlib.sha256(stdout.encode('utf-8')).hexdigest(),
            'stderr_sha256': hashlib.sha256(b'').hexdigest(),
            'execution_ms': 10.0,
            'elapsed_seconds': 0.01,
            'ok': True,
            'result': 'pass',
            'signal': None,
            'termination': None,
            'error': None,
        })

    # TKI provider compile (pos)
    receipts.append({
        'name': 'pos-tki-provider-compile',
        'argv': ['/sdk/bin/tokac', '-c', '/sdk/work/provider.tk', '-o', '/sdk/work/provider.o'],
        'cmd': ['/sdk/bin/tokac', '-c', '/sdk/work/provider.tk', '-o', '/sdk/work/provider.o'],
        'cwd': '/sdk/work',
        'exit_code': 0,
        'stdout': '',
        'stderr': '',
        'stdout_sha256': hashlib.sha256(b'').hexdigest(),
        'stderr_sha256': hashlib.sha256(b'').hexdigest(),
        'execution_ms': 15.0,
        'ok': True,
        'result': 'pass',
        'signal': None,
        'termination': None,
        'error': None,
    })

    # TKI missing interface (neg)
    missing_iface_stderr = 'error[E0456]: missing interface\n'
    missing_iface_cmd = {
        'name': 'neg-tki-missing-iface',
        'argv': ['/sdk/bin/tokac', '--check-only', '/sdk/work/consumer.tk'],
        'cmd': ['/sdk/bin/tokac', '--check-only', '/sdk/work/consumer.tk'],
        'cwd': '/sdk/work',
        'exit_code': 1,
        'stdout': '',
        'stderr': missing_iface_stderr,
        'stdout_sha256': hashlib.sha256(b'').hexdigest(),
        'stderr_sha256': hashlib.sha256(missing_iface_stderr.encode('utf-8')).hexdigest(),
        'execution_ms': 12.0,
        'ok': True,
        'result': 'pass',
        'expected_code': 'E0456',
        'artifact_absent': True,
        'signal': None,
        'termination': None,
        'error': None,
    }
    receipts.append(missing_iface_cmd)

    # TKI corrupt interface (neg)
    corrupt_iface_stderr = 'error[E0456]: corrupt interface\n'
    corrupt_iface_cmd = {
        'name': 'neg-tki-corrupt-iface',
        'argv': ['/sdk/bin/tokac', '--check-only', '/sdk/work/consumer.tk'],
        'cmd': ['/sdk/bin/tokac', '--check-only', '/sdk/work/consumer.tk'],
        'cwd': '/sdk/work',
        'exit_code': 1,
        'stdout': '',
        'stderr': corrupt_iface_stderr,
        'stdout_sha256': hashlib.sha256(b'').hexdigest(),
        'stderr_sha256': hashlib.sha256(corrupt_iface_stderr.encode('utf-8')).hexdigest(),
        'execution_ms': 12.0,
        'ok': True,
        'result': 'pass',
        'expected_code': 'E0456',
        'artifact_absent': True,
        'signal': None,
        'termination': None,
        'error': None,
    }
    receipts.append(corrupt_iface_cmd)

    # 29 negative controls x 3 modes = 87 receipts
    for cid, exp_code in policy.NEG_018_CASES:
        err_msg = f'error[{exp_code}]: negative test rejection\n'
        err_sha = hashlib.sha256(err_msg.encode('utf-8')).hexdigest()
        empty_sha = hashlib.sha256(b'').hexdigest()
        receipts.append({
            'name': f'neg-{cid}-check-only',
            'argv': ['/sdk/bin/tokac', '--check-only', f'/sdk/work/{cid}.tk'],
            'cmd': ['/sdk/bin/tokac', '--check-only', f'/sdk/work/{cid}.tk'],
            'cwd': '/sdk/work',
            'exit_code': 1,
            'stdout': '',
            'stderr': err_msg,
            'stdout_sha256': empty_sha,
            'stderr_sha256': err_sha,
            'execution_ms': 10.0,
            'ok': True,
            'result': 'pass',
            'expected_code': exp_code,
            'artifact_absent': True,
            'signal': None,
            'termination': None,
            'error': None,
        })
        receipts.append({
            'name': f'neg-{cid}-compile-obj',
            'argv': ['/sdk/bin/tokac', '-c', f'/sdk/work/{cid}.tk', '-o', f'/sdk/work/{cid}.o'],
            'cmd': ['/sdk/bin/tokac', '-c', f'/sdk/work/{cid}.tk', '-o', f'/sdk/work/{cid}.o'],
            'cwd': '/sdk/work',
            'exit_code': 1,
            'stdout': '',
            'stderr': err_msg,
            'stdout_sha256': empty_sha,
            'stderr_sha256': err_sha,
            'execution_ms': 10.0,
            'ok': True,
            'result': 'pass',
            'expected_code': exp_code,
            'artifact_absent': True,
            'signal': None,
            'termination': None,
            'error': None,
        })
        receipts.append({
            'name': f'neg-{cid}-emit-llvm',
            'argv': ['/sdk/bin/tokac', '--emit-llvm', f'/sdk/work/{cid}.tk', '-o', f'/sdk/work/{cid}.ll'],
            'cmd': ['/sdk/bin/tokac', '--emit-llvm', f'/sdk/work/{cid}.tk', '-o', f'/sdk/work/{cid}.ll'],
            'cwd': '/sdk/work',
            'exit_code': 1,
            'stdout': '',
            'stderr': err_msg,
            'stdout_sha256': empty_sha,
            'stderr_sha256': err_sha,
            'execution_ms': 10.0,
            'ok': True,
            'result': 'pass',
            'expected_code': exp_code,
            'artifact_absent': True,
            'signal': None,
            'termination': None,
            'error': None,
        })

    # 3 positive controls x 5 steps = 15 receipts
    for cid in policy.POS_018_CASES:
        empty_sha = hashlib.sha256(b'').hexdigest()
        receipts.append({
            'name': f'pos-{cid}-check-only',
            'argv': ['/sdk/bin/tokac', '--check-only', f'/sdk/work/{cid}.tk'],
            'cmd': ['/sdk/bin/tokac', '--check-only', f'/sdk/work/{cid}.tk'],
            'cwd': '/sdk/work',
            'exit_code': 0,
            'stdout': '',
            'stderr': '',
            'stdout_sha256': empty_sha,
            'stderr_sha256': empty_sha,
            'execution_ms': 20.0,
            'ok': True,
            'result': 'pass',
            'signal': None,
            'termination': None,
            'error': None,
        })
        receipts.append({
            'name': f'pos-{cid}-emit-llvm',
            'argv': ['/sdk/bin/tokac', '--emit-llvm', f'/sdk/work/{cid}.tk', '-o', f'/sdk/work/{cid}.ll'],
            'cmd': ['/sdk/bin/tokac', '--emit-llvm', f'/sdk/work/{cid}.tk', '-o', f'/sdk/work/{cid}.ll'],
            'cwd': '/sdk/work',
            'exit_code': 0,
            'stdout': '',
            'stderr': '',
            'stdout_sha256': empty_sha,
            'stderr_sha256': empty_sha,
            'execution_ms': 20.0,
            'ok': True,
            'result': 'pass',
            'signal': None,
            'termination': None,
            'error': None,
        })
        receipts.append({
            'name': f'pos-{cid}-compile-obj',
            'argv': ['/sdk/bin/tokac', '-c', f'/sdk/work/{cid}.tk', '-o', f'/sdk/work/{cid}.o'],
            'cmd': ['/sdk/bin/tokac', '-c', f'/sdk/work/{cid}.tk', '-o', f'/sdk/work/{cid}.o'],
            'cwd': '/sdk/work',
            'exit_code': 0,
            'stdout': '',
            'stderr': '',
            'stdout_sha256': empty_sha,
            'stderr_sha256': empty_sha,
            'execution_ms': 20.0,
            'ok': True,
            'result': 'pass',
            'signal': None,
            'termination': None,
            'error': None,
        })
        receipts.append({
            'name': f'pos-{cid}-binary-build',
            'argv': ['/sdk/bin/tokac', f'/sdk/work/{cid}.tk', '-o', f'/sdk/work/{cid}'],
            'cmd': ['/sdk/bin/tokac', f'/sdk/work/{cid}.tk', '-o', f'/sdk/work/{cid}'],
            'cwd': '/sdk/work',
            'exit_code': 0,
            'stdout': '',
            'stderr': '',
            'stdout_sha256': empty_sha,
            'stderr_sha256': empty_sha,
            'execution_ms': 25.0,
            'ok': True,
            'result': 'pass',
            'signal': None,
            'termination': None,
            'error': None,
        })
        receipts.append({
            'name': f'pos-{cid}-native-execution',
            'argv': [f'/sdk/work/{cid}'],
            'cmd': [f'/sdk/work/{cid}'],
            'cwd': '/sdk/work',
            'exit_code': 0,
            'stdout': '',
            'stderr': '',
            'stdout_sha256': empty_sha,
            'stderr_sha256': empty_sha,
            'execution_ms': 15.0,
            'ok': True,
            'result': 'pass',
            'signal': None,
            'termination': None,
            'error': None,
        })

    # Compositional convergence (pos)
    conv_stdout = '60/60 convergence passed\n'
    receipts.append({
        'name': 'pos-compositional-convergence',
        'argv': [sys.executable, '/sdk/test_compositional_convergence.py', '--build-dir', '/sdk'],
        'cmd': [sys.executable, '/sdk/test_compositional_convergence.py', '--build-dir', '/sdk'],
        'cwd': '/sdk/work',
        'exit_code': 0,
        'stdout': conv_stdout,
        'stderr': '',
        'stdout_sha256': hashlib.sha256(conv_stdout.encode('utf-8')).hexdigest(),
        'stderr_sha256': hashlib.sha256(b'').hexdigest(),
        'execution_ms': 50.0,
        'ok': True,
        'result': 'pass',
        'signal': None,
        'termination': None,
        'error': None,
    })

    return {
        'schema': 'toka.0.18-candidate-controls',
        'version': 1,
        'result': 'pass',
        'candidate_revision': revision,
        'version_label': label,
        'target': target,
        'build_testing': False,
        'groups': ['G-018-cede-self-async-trait'],
        'control_script_name': 'test_0_18_candidate.py',
        'control_script_sha256': ctrl_sha,
        'four_tool_versions': {
            'tokac': f'tokac {ver}',
            'toka': f'toka {ver}',
            'tokafmt': f'tokafmt {ver}',
            'tokalsp': f'tokalsp {ver}',
        },
        'SDK_root': '/sdk',
        'source_hidden_tki': {
            'provider_tki_sha256': p_tki_sha,
            'provider_object_sha256': p_obj_sha,
            'consumed_tki_sha256': p_tki_sha,
            'consumed_object_sha256': p_obj_sha,
            'missing_interface_rejected': True,
            'corrupt_interface_rejected': True,
            'consumer_result': 'pass',
            'provider_source_present': False,
            'missing_interface_command': missing_iface_cmd,
            'corrupt_interface_command': corrupt_iface_cmd,
        },
        'negative_controls': {
            'total': 29,
            'passed': 29,
            'modes': ['--check-only', '-c', '--emit-llvm'],
        },
        'positive_controls': {
            'total': 3,
            'passed': 3,
            'native_rc0': True,
        },
        'compositional_convergence': {
            'total': 60,
            'passed': 60,
        },
        'counts': {
            'total_receipts': len(receipts),
            'passed': len(receipts),
            'failed': 0,
            'groups': {
                'version': 4,
                'source_hidden_tki': 3,
                'negative_controls': 87,
                'positive_controls': 15,
                'compositional_convergence': 1,
            },
        },
        'receipts': receipts,
    }


def valid_candidate_019(revision, label, target):
    ver = label.removeprefix('v')
    ctrl_sha = policy.expected_019_script_sha256() or 'f'*64
    p_tki_sha = hashlib.sha256(b'provider.tki-bytes-019').hexdigest()
    p_obj_sha = hashlib.sha256(b'provider.o-bytes-019').hexdigest()

    receipts = []

    for tool in ('tokac', 'toka', 'tokafmt', 'tokalsp'):
        stdout = f'{tool} {ver}\n'
        receipts.append({
            'name': f'version-{tool}',
            'argv': [f'/sdk/bin/{tool}', '--version'],
            'cmd': [f'/sdk/bin/{tool}', '--version'],
            'cwd': '/sdk/work',
            'exit_code': 0,
            'stdout': stdout,
            'stderr': '',
            'stdout_sha256': hashlib.sha256(stdout.encode('utf-8')).hexdigest(),
            'stderr_sha256': hashlib.sha256(b'').hexdigest(),
            'execution_ms': 10.0,
            'elapsed_seconds': 0.01,
            'ok': True,
            'result': 'pass',
            'signal': None,
            'termination': None,
            'error': None,
        })

    receipts.append({
        'name': 'pos-tki-provider-compile',
        'argv': ['/sdk/bin/tokac', '-c', '--emit-interface', '/sdk/work/encap_019_provider.tk', '-o', '/sdk/work/encap_019_provider.o'],
        'cmd': ['/sdk/bin/tokac', '-c', '--emit-interface', '/sdk/work/encap_019_provider.tk', '-o', '/sdk/work/encap_019_provider.o'],
        'cwd': '/sdk/work',
        'exit_code': 0,
        'stdout': '',
        'stderr': '',
        'stdout_sha256': hashlib.sha256(b'').hexdigest(),
        'stderr_sha256': hashlib.sha256(b'').hexdigest(),
        'execution_ms': 15.0,
        'ok': True,
        'result': 'pass',
        'signal': None,
        'termination': None,
        'error': None,
    })

    missing_iface_stderr = 'error[E0901]: missing interface\n'
    missing_iface_cmd = {
        'name': 'neg-tki-missing-iface',
        'argv': ['/sdk/bin/tokac', '--check-only', '/sdk/work/consumer.tk'],
        'cmd': ['/sdk/bin/tokac', '--check-only', '/sdk/work/consumer.tk'],
        'cwd': '/sdk/work',
        'exit_code': 1,
        'stdout': '',
        'stderr': missing_iface_stderr,
        'stdout_sha256': hashlib.sha256(b'').hexdigest(),
        'stderr_sha256': hashlib.sha256(missing_iface_stderr.encode('utf-8')).hexdigest(),
        'execution_ms': 12.0,
        'ok': True,
        'result': 'pass',
        'expected_code': 'E0901',
        'artifact_absent': True,
        'signal': None,
        'termination': None,
        'error': None,
    }
    receipts.append(missing_iface_cmd)

    corrupt_iface_stderr = 'error[E0901]: corrupt interface\n'
    corrupt_iface_cmd = {
        'name': 'neg-tki-corrupt-iface',
        'argv': ['/sdk/bin/tokac', '--check-only', '/sdk/work/consumer.tk'],
        'cmd': ['/sdk/bin/tokac', '--check-only', '/sdk/work/consumer.tk'],
        'cwd': '/sdk/work',
        'exit_code': 1,
        'stdout': '',
        'stderr': corrupt_iface_stderr,
        'stdout_sha256': hashlib.sha256(b'').hexdigest(),
        'stderr_sha256': hashlib.sha256(corrupt_iface_stderr.encode('utf-8')).hexdigest(),
        'execution_ms': 12.0,
        'ok': True,
        'result': 'pass',
        'expected_code': 'E0901',
        'artifact_absent': True,
        'signal': None,
        'termination': None,
        'error': None,
    }
    receipts.append(corrupt_iface_cmd)

    format5_iface_stderr = 'error[E0901]: Incompatible or stale interface file: encap_019_provider.tki (Interface format version mismatch (expected 6, got 5))\n'
    format5_iface_cmd = {
        'name': 'neg-tki-format5-iface',
        'argv': ['/sdk/bin/tokac', '--check-only', '/sdk/work/consumer.tk'],
        'cmd': ['/sdk/bin/tokac', '--check-only', '/sdk/work/consumer.tk'],
        'cwd': '/sdk/work',
        'exit_code': 1,
        'stdout': '',
        'stderr': format5_iface_stderr,
        'stdout_sha256': hashlib.sha256(b'').hexdigest(),
        'stderr_sha256': hashlib.sha256(format5_iface_stderr.encode('utf-8')).hexdigest(),
        'execution_ms': 12.0,
        'ok': True,
        'result': 'pass',
        'expected_code': 'E0901',
        'artifact_absent': True,
        'signal': None,
        'termination': None,
        'error': None,
    }
    receipts.append(format5_iface_cmd)

    epoch018_iface_stderr = 'error[E0901]: Incompatible or stale interface file: encap_019_provider.tki (Interface encap_epoch mismatch (expected 0.19, got 0.18))\n'
    epoch018_iface_cmd = {
        'name': 'neg-tki-epoch018-iface',
        'argv': ['/sdk/bin/tokac', '--check-only', '/sdk/work/consumer.tk'],
        'cmd': ['/sdk/bin/tokac', '--check-only', '/sdk/work/consumer.tk'],
        'cwd': '/sdk/work',
        'exit_code': 1,
        'stdout': '',
        'stderr': epoch018_iface_stderr,
        'stdout_sha256': hashlib.sha256(b'').hexdigest(),
        'stderr_sha256': hashlib.sha256(epoch018_iface_stderr.encode('utf-8')).hexdigest(),
        'execution_ms': 12.0,
        'ok': True,
        'result': 'pass',
        'expected_code': 'E0901',
        'artifact_absent': True,
        'signal': None,
        'termination': None,
        'error': None,
    }
    receipts.append(epoch018_iface_cmd)

    for cid, exp_code in policy.NEG_019_CASES:
        err_msg = f'error[{exp_code}]: negative test rejection\n'
        err_sha = hashlib.sha256(err_msg.encode('utf-8')).hexdigest()
        empty_sha = hashlib.sha256(b'').hexdigest()
        receipts.append({
            'name': f'neg-{cid}-check-only',
            'argv': ['/sdk/bin/tokac', '--check-only', f'/sdk/work/{cid}.tk'],
            'cmd': ['/sdk/bin/tokac', '--check-only', f'/sdk/work/{cid}.tk'],
            'cwd': '/sdk/work',
            'exit_code': 1,
            'stdout': '',
            'stderr': err_msg,
            'stdout_sha256': empty_sha,
            'stderr_sha256': err_sha,
            'execution_ms': 10.0,
            'ok': True,
            'result': 'pass',
            'expected_code': exp_code,
            'artifact_absent': True,
            'signal': None,
            'termination': None,
            'error': None,
        })
        receipts.append({
            'name': f'neg-{cid}-compile-obj',
            'argv': ['/sdk/bin/tokac', '-c', f'/sdk/work/{cid}.tk', '-o', f'/sdk/work/{cid}.o'],
            'cmd': ['/sdk/bin/tokac', '-c', f'/sdk/work/{cid}.tk', '-o', f'/sdk/work/{cid}.o'],
            'cwd': '/sdk/work',
            'exit_code': 1,
            'stdout': '',
            'stderr': err_msg,
            'stdout_sha256': empty_sha,
            'stderr_sha256': err_sha,
            'execution_ms': 10.0,
            'ok': True,
            'result': 'pass',
            'expected_code': exp_code,
            'artifact_absent': True,
            'signal': None,
            'termination': None,
            'error': None,
        })
        receipts.append({
            'name': f'neg-{cid}-emit-llvm',
            'argv': ['/sdk/bin/tokac', '--emit-llvm', f'/sdk/work/{cid}.tk', '-o', f'/sdk/work/{cid}.ll'],
            'cmd': ['/sdk/bin/tokac', '--emit-llvm', f'/sdk/work/{cid}.tk', '-o', f'/sdk/work/{cid}.ll'],
            'cwd': '/sdk/work',
            'exit_code': 1,
            'stdout': '',
            'stderr': err_msg,
            'stdout_sha256': empty_sha,
            'stderr_sha256': err_sha,
            'execution_ms': 10.0,
            'ok': True,
            'result': 'pass',
            'expected_code': exp_code,
            'artifact_absent': True,
            'signal': None,
            'termination': None,
            'error': None,
        })

    for cid in policy.POS_019_CASES:
        empty_sha = hashlib.sha256(b'').hexdigest()
        receipts.append({
            'name': f'pos-{cid}-check-only',
            'argv': ['/sdk/bin/tokac', '--check-only', f'/sdk/work/{cid}.tk'],
            'cmd': ['/sdk/bin/tokac', '--check-only', f'/sdk/work/{cid}.tk'],
            'cwd': '/sdk/work',
            'exit_code': 0,
            'stdout': '',
            'stderr': '',
            'stdout_sha256': empty_sha,
            'stderr_sha256': empty_sha,
            'execution_ms': 20.0,
            'ok': True,
            'result': 'pass',
            'signal': None,
            'termination': None,
            'error': None,
        })
        receipts.append({
            'name': f'pos-{cid}-emit-llvm',
            'argv': ['/sdk/bin/tokac', '--emit-llvm', f'/sdk/work/{cid}.tk', '-o', f'/sdk/work/{cid}.ll'],
            'cmd': ['/sdk/bin/tokac', '--emit-llvm', f'/sdk/work/{cid}.tk', '-o', f'/sdk/work/{cid}.ll'],
            'cwd': '/sdk/work',
            'exit_code': 0,
            'stdout': '',
            'stderr': '',
            'stdout_sha256': empty_sha,
            'stderr_sha256': empty_sha,
            'execution_ms': 20.0,
            'ok': True,
            'result': 'pass',
            'signal': None,
            'termination': None,
            'error': None,
        })
        receipts.append({
            'name': f'pos-{cid}-compile-obj',
            'argv': ['/sdk/bin/tokac', '-c', f'/sdk/work/{cid}.tk', '-o', f'/sdk/work/{cid}.o'],
            'cmd': ['/sdk/bin/tokac', '-c', f'/sdk/work/{cid}.tk', '-o', f'/sdk/work/{cid}.o'],
            'cwd': '/sdk/work',
            'exit_code': 0,
            'stdout': '',
            'stderr': '',
            'stdout_sha256': empty_sha,
            'stderr_sha256': empty_sha,
            'execution_ms': 20.0,
            'ok': True,
            'result': 'pass',
            'signal': None,
            'termination': None,
            'error': None,
        })
        receipts.append({
            'name': f'pos-{cid}-binary-build',
            'argv': ['/sdk/bin/tokac', f'/sdk/work/{cid}.tk', '-o', f'/sdk/work/{cid}'],
            'cmd': ['/sdk/bin/tokac', f'/sdk/work/{cid}.tk', '-o', f'/sdk/work/{cid}'],
            'cwd': '/sdk/work',
            'exit_code': 0,
            'stdout': '',
            'stderr': '',
            'stdout_sha256': empty_sha,
            'stderr_sha256': empty_sha,
            'execution_ms': 25.0,
            'ok': True,
            'result': 'pass',
            'signal': None,
            'termination': None,
            'error': None,
        })
        receipts.append({
            'name': f'pos-{cid}-native-execution',
            'argv': [f'/sdk/work/{cid}'],
            'cmd': [f'/sdk/work/{cid}'],
            'cwd': '/sdk/work',
            'exit_code': 0,
            'stdout': '',
            'stderr': '',
            'stdout_sha256': empty_sha,
            'stderr_sha256': empty_sha,
            'execution_ms': 15.0,
            'ok': True,
            'result': 'pass',
            'signal': None,
            'termination': None,
            'error': None,
        })

    vis_stdout = 'All 41 Stage 2/4.1 verification checks PASSED.\n'
    receipts.append({
        'name': 'pos-019-visibility-matrix',
        'argv': [sys.executable, '/sdk/test_019_stage2_visibility_sema.py', '--build-dir', '/sdk'],
        'cmd': [sys.executable, '/sdk/test_019_stage2_visibility_sema.py', '--build-dir', '/sdk'],
        'cwd': '/sdk/work',
        'exit_code': 0,
        'stdout': vis_stdout,
        'stderr': '',
        'stdout_sha256': hashlib.sha256(vis_stdout.encode('utf-8')).hexdigest(),
        'stderr_sha256': hashlib.sha256(b'').hexdigest(),
        'execution_ms': 50.0,
        'ok': True,
        'result': 'pass',
        'signal': None,
        'termination': None,
        'error': None,
    })

    conv_stdout = '60/60 convergence passed\n'
    receipts.append({
        'name': 'pos-compositional-convergence',
        'argv': [sys.executable, '/sdk/test_compositional_convergence.py', '--build-dir', '/sdk'],
        'cmd': [sys.executable, '/sdk/test_compositional_convergence.py', '--build-dir', '/sdk'],
        'cwd': '/sdk/work',
        'exit_code': 0,
        'stdout': conv_stdout,
        'stderr': '',
        'stdout_sha256': hashlib.sha256(conv_stdout.encode('utf-8')).hexdigest(),
        'stderr_sha256': hashlib.sha256(b'').hexdigest(),
        'execution_ms': 50.0,
        'ok': True,
        'result': 'pass',
        'signal': None,
        'termination': None,
        'error': None,
    })

    return {
        'schema': 'toka.0.19-candidate-controls',
        'version': 1,
        'result': 'pass',
        'candidate_revision': revision,
        'version_label': label,
        'target': target,
        'build_testing': False,
        'default_encap_epoch': '0.19',
        'interface_format_version': 6,
        'groups': ['G-019-encap-field-visibility'],
        'fixtures_digest': policy.EXPECTED_019_FIXTURES_DIGEST,
        'control_script_name': 'test_0_19_candidate.py',
        'control_script_sha256': ctrl_sha,
        'four_tool_versions': {
            'tokac': f'tokac {ver}',
            'toka': f'toka {ver}',
            'tokafmt': f'tokafmt {ver}',
            'tokalsp': f'tokalsp {ver}',
        },
        'SDK_root': '/sdk',
        'source_hidden_tki': {
            'provider_format_version': 6,
            'provider_encap_epoch': '0.19',
            'provider_tki_sha256': p_tki_sha,
            'provider_object_sha256': p_obj_sha,
            'consumed_tki_sha256': p_tki_sha,
            'consumed_object_sha256': p_obj_sha,
            'missing_interface_rejected': True,
            'corrupt_interface_rejected': True,
            'format5_interface_rejected': True,
            'epoch018_interface_rejected': True,
            'consumer_result': 'pass',
            'provider_source_present': False,
            'missing_interface_command': missing_iface_cmd,
            'corrupt_interface_command': corrupt_iface_cmd,
            'format5_interface_command': format5_iface_cmd,
            'epoch018_interface_command': epoch018_iface_cmd,
        },
        'negative_controls': {
            'total': 10,
            'passed': 10,
            'modes': ['--check-only', '-c', '--emit-llvm'],
        },
        'positive_controls': {
            'total': 3,
            'passed': 3,
            'native_rc0': True,
        },
        'visibility_matrix': {
            'total': 41,
            'passed': 41,
        },
        'compositional_convergence': {
            'total': 60,
            'passed': 60,
        },
        'counts': {
            'total_receipts': len(receipts),
            'passed': len(receipts),
            'failed': 0,
            'groups': {
                'version': 4,
                'source_hidden_tki': 5,
                'negative_controls': 30,
                'positive_controls': 15,
                'visibility_matrix': 1,
                'compositional_convergence': 1,
            },
        },
        'receipts': receipts,
    }


def valid_candidate_020(revision, label, target):
    ver = label.removeprefix('v')
    ctrl_sha = policy.expected_020_script_sha256() or 'f'*64
    p_tki_sha = hashlib.sha256(b'provider.tki-bytes-020').hexdigest()
    p_obj_sha = hashlib.sha256(b'provider.o-bytes-020').hexdigest()

    receipts = []

    for tool in ('tokac', 'toka', 'tokafmt', 'tokalsp'):
        stdout = f'{tool} {ver}\n'
        receipts.append({
            'name': f'version-{tool}',
            'argv': [f'/sdk/bin/{tool}', '--version'],
            'cmd': [f'/sdk/bin/{tool}', '--version'],
            'cwd': '/sdk/work',
            'exit_code': 0,
            'stdout': stdout,
            'stderr': '',
            'stdout_sha256': hashlib.sha256(stdout.encode('utf-8')).hexdigest(),
            'stderr_sha256': hashlib.sha256(b'').hexdigest(),
            'execution_ms': 10.0,
            'elapsed_seconds': 0.01,
            'ok': True,
            'result': 'pass',
            'signal': None,
            'termination': None,
            'error': None,
        })

    receipts.append({
        'name': 'pos-tki-provider-compile',
        'argv': ['/sdk/bin/tokac', '-c', '--emit-interface', '/sdk/work/raw_hats_020_provider.tk', '-o', '/sdk/work/raw_hats_020_provider.o'],
        'cmd': ['/sdk/bin/tokac', '-c', '--emit-interface', '/sdk/work/raw_hats_020_provider.tk', '-o', '/sdk/work/raw_hats_020_provider.o'],
        'cwd': '/sdk/work',
        'exit_code': 0,
        'stdout': '',
        'stderr': '',
        'stdout_sha256': hashlib.sha256(b'').hexdigest(),
        'stderr_sha256': hashlib.sha256(b'').hexdigest(),
        'execution_ms': 15.0,
        'ok': True,
        'result': 'pass',
        'signal': None,
        'termination': None,
        'error': None,
    })

    missing_iface_stderr = 'error[E0901]: missing interface\n'
    missing_iface_cmd = {
        'name': 'neg-tki-missing-iface',
        'argv': ['/sdk/bin/tokac', '--check-only', '/sdk/work/consumer.tk'],
        'cmd': ['/sdk/bin/tokac', '--check-only', '/sdk/work/consumer.tk'],
        'cwd': '/sdk/work',
        'exit_code': 1,
        'stdout': '',
        'stderr': missing_iface_stderr,
        'stdout_sha256': hashlib.sha256(b'').hexdigest(),
        'stderr_sha256': hashlib.sha256(missing_iface_stderr.encode('utf-8')).hexdigest(),
        'execution_ms': 12.0,
        'ok': True,
        'result': 'pass',
        'expected_code': 'E0901',
        'artifact_absent': True,
        'signal': None,
        'termination': None,
        'error': None,
    }
    receipts.append(missing_iface_cmd)

    corrupt_iface_stderr = 'error[E0901]: corrupt interface\n'
    corrupt_iface_cmd = {
        'name': 'neg-tki-corrupt-iface',
        'argv': ['/sdk/bin/tokac', '--check-only', '/sdk/work/consumer.tk'],
        'cmd': ['/sdk/bin/tokac', '--check-only', '/sdk/work/consumer.tk'],
        'cwd': '/sdk/work',
        'exit_code': 1,
        'stdout': '',
        'stderr': corrupt_iface_stderr,
        'stdout_sha256': hashlib.sha256(b'').hexdigest(),
        'stderr_sha256': hashlib.sha256(corrupt_iface_stderr.encode('utf-8')).hexdigest(),
        'execution_ms': 12.0,
        'ok': True,
        'result': 'pass',
        'expected_code': 'E0901',
        'artifact_absent': True,
        'signal': None,
        'termination': None,
        'error': None,
    }
    receipts.append(corrupt_iface_cmd)

    format6_iface_stderr = 'error[E0901]: Incompatible or stale interface file: raw_hats_020_provider.tki (Interface format version mismatch (expected 7, got 6))\n'
    format6_iface_cmd = {
        'name': 'neg-tki-format6-iface',
        'argv': ['/sdk/bin/tokac', '--check-only', '/sdk/work/consumer.tk'],
        'cmd': ['/sdk/bin/tokac', '--check-only', '/sdk/work/consumer.tk'],
        'cwd': '/sdk/work',
        'exit_code': 1,
        'stdout': '',
        'stderr': format6_iface_stderr,
        'stdout_sha256': hashlib.sha256(b'').hexdigest(),
        'stderr_sha256': hashlib.sha256(format6_iface_stderr.encode('utf-8')).hexdigest(),
        'execution_ms': 12.0,
        'ok': True,
        'result': 'pass',
        'expected_code': 'E0901',
        'artifact_absent': True,
        'signal': None,
        'termination': None,
        'error': None,
    }
    receipts.append(format6_iface_cmd)

    lang019_iface_stderr = 'error[E0901]: Incompatible or stale interface file: raw_hats_020_provider.tki (Interface language_epoch mismatch (expected 0.20, got 0.19))\n'
    lang019_iface_cmd = {
        'name': 'neg-tki-lang019-iface',
        'argv': ['/sdk/bin/tokac', '--check-only', '/sdk/work/consumer.tk'],
        'cmd': ['/sdk/bin/tokac', '--check-only', '/sdk/work/consumer.tk'],
        'cwd': '/sdk/work',
        'exit_code': 1,
        'stdout': '',
        'stderr': lang019_iface_stderr,
        'stdout_sha256': hashlib.sha256(b'').hexdigest(),
        'stderr_sha256': hashlib.sha256(lang019_iface_stderr.encode('utf-8')).hexdigest(),
        'execution_ms': 12.0,
        'ok': True,
        'result': 'pass',
        'expected_code': 'E0901',
        'artifact_absent': True,
        'signal': None,
        'termination': None,
        'error': None,
    }
    receipts.append(lang019_iface_cmd)

    epoch018_iface_stderr = 'error[E0901]: Incompatible or stale interface file: raw_hats_020_provider.tki (Interface encap_epoch mismatch (expected 0.19, got 0.18))\n'
    epoch018_iface_cmd = {
        'name': 'neg-tki-epoch018-iface',
        'argv': ['/sdk/bin/tokac', '--check-only', '/sdk/work/consumer.tk'],
        'cmd': ['/sdk/bin/tokac', '--check-only', '/sdk/work/consumer.tk'],
        'cwd': '/sdk/work',
        'exit_code': 1,
        'stdout': '',
        'stderr': epoch018_iface_stderr,
        'stdout_sha256': hashlib.sha256(b'').hexdigest(),
        'stderr_sha256': hashlib.sha256(epoch018_iface_stderr.encode('utf-8')).hexdigest(),
        'execution_ms': 12.0,
        'ok': True,
        'result': 'pass',
        'expected_code': 'E0901',
        'artifact_absent': True,
        'signal': None,
        'termination': None,
        'error': None,
    }
    receipts.append(epoch018_iface_cmd)

    for cid, exp_code in policy.NEG_020_CASES:
        err_msg = f'error[{exp_code}]: negative test rejection\n'
        err_sha = hashlib.sha256(err_msg.encode('utf-8')).hexdigest()
        empty_sha = hashlib.sha256(b'').hexdigest()
        receipts.append({
            'name': f'neg-{cid}-check-only',
            'argv': ['/sdk/bin/tokac', '--check-only', f'/sdk/work/{cid}.tk'],
            'cmd': ['/sdk/bin/tokac', '--check-only', f'/sdk/work/{cid}.tk'],
            'cwd': '/sdk/work',
            'exit_code': 1,
            'stdout': '',
            'stderr': err_msg,
            'stdout_sha256': empty_sha,
            'stderr_sha256': err_sha,
            'execution_ms': 10.0,
            'ok': True,
            'result': 'pass',
            'expected_code': exp_code,
            'artifact_absent': True,
            'signal': None,
            'termination': None,
            'error': None,
        })
        receipts.append({
            'name': f'neg-{cid}-compile-obj',
            'argv': ['/sdk/bin/tokac', '-c', f'/sdk/work/{cid}.tk', '-o', f'/sdk/work/{cid}.o'],
            'cmd': ['/sdk/bin/tokac', '-c', f'/sdk/work/{cid}.tk', '-o', f'/sdk/work/{cid}.o'],
            'cwd': '/sdk/work',
            'exit_code': 1,
            'stdout': '',
            'stderr': err_msg,
            'stdout_sha256': empty_sha,
            'stderr_sha256': err_sha,
            'execution_ms': 10.0,
            'ok': True,
            'result': 'pass',
            'expected_code': exp_code,
            'artifact_absent': True,
            'signal': None,
            'termination': None,
            'error': None,
        })
        receipts.append({
            'name': f'neg-{cid}-emit-llvm',
            'argv': ['/sdk/bin/tokac', '--emit-llvm', f'/sdk/work/{cid}.tk', '-o', f'/sdk/work/{cid}.ll'],
            'cmd': ['/sdk/bin/tokac', '--emit-llvm', f'/sdk/work/{cid}.tk', '-o', f'/sdk/work/{cid}.ll'],
            'cwd': '/sdk/work',
            'exit_code': 1,
            'stdout': '',
            'stderr': err_msg,
            'stdout_sha256': empty_sha,
            'stderr_sha256': err_sha,
            'execution_ms': 10.0,
            'ok': True,
            'result': 'pass',
            'expected_code': exp_code,
            'artifact_absent': True,
            'signal': None,
            'termination': None,
            'error': None,
        })

    for cid in policy.POS_020_CASES:
        empty_sha = hashlib.sha256(b'').hexdigest()
        receipts.append({
            'name': f'pos-{cid}-check-only',
            'argv': ['/sdk/bin/tokac', '--check-only', f'/sdk/work/{cid}.tk'],
            'cmd': ['/sdk/bin/tokac', '--check-only', f'/sdk/work/{cid}.tk'],
            'cwd': '/sdk/work',
            'exit_code': 0,
            'stdout': '',
            'stderr': '',
            'stdout_sha256': empty_sha,
            'stderr_sha256': empty_sha,
            'execution_ms': 20.0,
            'ok': True,
            'result': 'pass',
            'signal': None,
            'termination': None,
            'error': None,
        })
        receipts.append({
            'name': f'pos-{cid}-emit-llvm',
            'argv': ['/sdk/bin/tokac', '--emit-llvm', f'/sdk/work/{cid}.tk', '-o', f'/sdk/work/{cid}.ll'],
            'cmd': ['/sdk/bin/tokac', '--emit-llvm', f'/sdk/work/{cid}.tk', '-o', f'/sdk/work/{cid}.ll'],
            'cwd': '/sdk/work',
            'exit_code': 0,
            'stdout': '',
            'stderr': '',
            'stdout_sha256': empty_sha,
            'stderr_sha256': empty_sha,
            'execution_ms': 20.0,
            'ok': True,
            'result': 'pass',
            'signal': None,
            'termination': None,
            'error': None,
        })
        receipts.append({
            'name': f'pos-{cid}-compile-obj',
            'argv': ['/sdk/bin/tokac', '-c', f'/sdk/work/{cid}.tk', '-o', f'/sdk/work/{cid}.o'],
            'cmd': ['/sdk/bin/tokac', '-c', f'/sdk/work/{cid}.tk', '-o', f'/sdk/work/{cid}.o'],
            'cwd': '/sdk/work',
            'exit_code': 0,
            'stdout': '',
            'stderr': '',
            'stdout_sha256': empty_sha,
            'stderr_sha256': empty_sha,
            'execution_ms': 20.0,
            'ok': True,
            'result': 'pass',
            'signal': None,
            'termination': None,
            'error': None,
        })
        receipts.append({
            'name': f'pos-{cid}-binary-build',
            'argv': ['/sdk/bin/tokac', f'/sdk/work/{cid}.tk', '-o', f'/sdk/work/{cid}'],
            'cmd': ['/sdk/bin/tokac', f'/sdk/work/{cid}.tk', '-o', f'/sdk/work/{cid}'],
            'cwd': '/sdk/work',
            'exit_code': 0,
            'stdout': '',
            'stderr': '',
            'stdout_sha256': empty_sha,
            'stderr_sha256': empty_sha,
            'execution_ms': 25.0,
            'ok': True,
            'result': 'pass',
            'signal': None,
            'termination': None,
            'error': None,
        })
        receipts.append({
            'name': f'pos-{cid}-native-execution',
            'argv': [f'/sdk/work/{cid}'],
            'cmd': [f'/sdk/work/{cid}'],
            'cwd': '/sdk/work',
            'exit_code': 0,
            'stdout': '',
            'stderr': '',
            'stdout_sha256': empty_sha,
            'stderr_sha256': empty_sha,
            'execution_ms': 15.0,
            'ok': True,
            'result': 'pass',
            'signal': None,
            'termination': None,
            'error': None,
        })

    fmt_stdout = 'pub fn format_probe(**pp: i32, *?#pq: i32, ?*qp: i32, ??qq: i32) -> i32 {\n    return 0\n}\n'
    fmt_sha = hashlib.sha256(fmt_stdout.encode('utf-8')).hexdigest()
    for pname in ('pos-tokafmt-pass1', 'pos-tokafmt-pass2'):
        receipts.append({
            'name': pname,
            'argv': ['/sdk/bin/tokafmt', '/sdk/work/fmt_020_probe.tk'],
            'cmd': ['/sdk/bin/tokafmt', '/sdk/work/fmt_020_probe.tk'],
            'cwd': '/sdk/work',
            'exit_code': 0,
            'stdout': fmt_stdout,
            'stderr': '',
            'stdout_sha256': fmt_sha,
            'stderr_sha256': hashlib.sha256(b'').hexdigest(),
            'execution_ms': 10.0,
            'ok': True,
            'result': 'pass',
            'signal': None,
            'termination': None,
            'error': None,
        })

    vis_stdout = 'All 41 Stage 2/4.1 verification checks PASSED.\n'
    receipts.append({
        'name': 'pos-019-visibility-matrix',
        'argv': [sys.executable, '/sdk/test_019_stage2_visibility_sema.py', '--build-dir', '/sdk'],
        'cmd': [sys.executable, '/sdk/test_019_stage2_visibility_sema.py', '--build-dir', '/sdk'],
        'cwd': '/sdk/work',
        'exit_code': 0,
        'stdout': vis_stdout,
        'stderr': '',
        'stdout_sha256': hashlib.sha256(vis_stdout.encode('utf-8')).hexdigest(),
        'stderr_sha256': hashlib.sha256(b'').hexdigest(),
        'execution_ms': 50.0,
        'ok': True,
        'result': 'pass',
        'signal': None,
        'termination': None,
        'error': None,
    })

    conv_stdout = '60/60 convergence passed\n'
    receipts.append({
        'name': 'pos-compositional-convergence',
        'argv': [sys.executable, '/sdk/test_compositional_convergence.py', '--build-dir', '/sdk'],
        'cmd': [sys.executable, '/sdk/test_compositional_convergence.py', '--build-dir', '/sdk'],
        'cwd': '/sdk/work',
        'exit_code': 0,
        'stdout': conv_stdout,
        'stderr': '',
        'stdout_sha256': hashlib.sha256(conv_stdout.encode('utf-8')).hexdigest(),
        'stderr_sha256': hashlib.sha256(b'').hexdigest(),
        'execution_ms': 50.0,
        'ok': True,
        'result': 'pass',
        'signal': None,
        'termination': None,
        'error': None,
    })

    return {
        'schema': 'toka.0.20-candidate-controls',
        'version': 1,
        'result': 'pass',
        'candidate_revision': revision,
        'version_label': label,
        'target': target,
        'build_testing': False,
        'default_language_epoch': '0.20',
        'default_encap_epoch': '0.19',
        'interface_format_version': 7,
        'groups': ['G-020-raw-pointer-hats'],
        'fixtures_digest': policy.EXPECTED_020_FIXTURES_DIGEST,
        'control_script_name': 'test_0_20_candidate.py',
        'control_script_sha256': ctrl_sha,
        'four_tool_versions': {
            'tokac': f'tokac {ver}',
            'toka': f'toka {ver}',
            'tokafmt': f'tokafmt {ver}',
            'tokalsp': f'tokalsp {ver}',
        },
        'SDK_root': '/sdk',
        'source_hidden_tki': {
            'provider_format_version': 7,
            'provider_language_epoch': '0.20',
            'provider_encap_epoch': '0.19',
            'provider_tki_sha256': p_tki_sha,
            'provider_object_sha256': p_obj_sha,
            'consumed_tki_sha256': p_tki_sha,
            'consumed_object_sha256': p_obj_sha,
            'missing_interface_rejected': True,
            'corrupt_interface_rejected': True,
            'format6_interface_rejected': True,
            'lang019_interface_rejected': True,
            'epoch018_interface_rejected': True,
            'consumer_result': 'pass',
            'provider_source_present': False,
            'missing_interface_command': missing_iface_cmd,
            'corrupt_interface_command': corrupt_iface_cmd,
            'format6_interface_command': format6_iface_cmd,
            'lang019_interface_command': lang019_iface_cmd,
            'epoch018_interface_command': epoch018_iface_cmd,
        },
        'negative_controls': {
            'total': 16,
            'passed': 16,
            'modes': ['--check-only', '-c', '--emit-llvm'],
        },
        'positive_controls': {
            'total': 4,
            'passed': 4,
            'native_rc0': True,
        },
        'tokafmt_idempotence': {
            'passes': 2,
            'idempotent': True,
            'sha256': fmt_sha,
        },
        'visibility_matrix': {
            'total': 41,
            'passed': 41,
        },
        'compositional_convergence': {
            'total': 60,
            'passed': 60,
        },
        'counts': {
            'total_receipts': len(receipts),
            'passed': len(receipts),
            'failed': 0,
            'groups': {
                'version': 4,
                'source_hidden_tki': 6,
                'negative_controls': 48,
                'positive_controls': 20,
                'tokafmt_idempotence': 2,
                'visibility_matrix': 1,
                'compositional_convergence': 1,
            },
        },
        'receipts': receipts,
    }


def valid_candidate_021(revision, label, target):
    ver = label.removeprefix('v')
    ctrl_sha = policy.expected_021_script_sha256() or 'f'*64
    p_tki_sha = hashlib.sha256(b'provider.tki-bytes-021').hexdigest()
    p_obj_sha = hashlib.sha256(b'provider.o-bytes-021').hexdigest()

    receipts = []

    for tool in ('tokac', 'toka', 'tokafmt', 'tokalsp'):
        stdout = f'{tool} {ver}\n'
        receipts.append({
            'name': f'version-{tool}',
            'argv': [f'/sdk/bin/{tool}', '--version'],
            'cmd': [f'/sdk/bin/{tool}', '--version'],
            'cwd': '/sdk/work',
            'exit_code': 0,
            'stdout': stdout,
            'stderr': '',
            'stdout_sha256': hashlib.sha256(stdout.encode('utf-8')).hexdigest(),
            'stderr_sha256': hashlib.sha256(b'').hexdigest(),
            'execution_ms': 10.0,
            'elapsed_seconds': 0.01,
            'ok': True,
            'result': 'pass',
            'signal': None,
            'termination': None,
            'error': None,
        })

    receipts.append({
        'name': 'pos-tki-provider-compile',
        'argv': ['/sdk/bin/tokac', '-c', '--emit-interface', '/sdk/work/colon_021_provider.tk', '-o', '/sdk/work/colon_021_provider.o'],
        'cmd': ['/sdk/bin/tokac', '-c', '--emit-interface', '/sdk/work/colon_021_provider.tk', '-o', '/sdk/work/colon_021_provider.o'],
        'cwd': '/sdk/work',
        'exit_code': 0,
        'stdout': '',
        'stderr': '',
        'stdout_sha256': hashlib.sha256(b'').hexdigest(),
        'stderr_sha256': hashlib.sha256(b'').hexdigest(),
        'execution_ms': 15.0,
        'ok': True,
        'result': 'pass',
        'signal': None,
        'termination': None,
        'error': None,
    })

    def make_tki_neg(rname, stderr_msg):
        cmd_rec = {
            'name': rname,
            'argv': ['/sdk/bin/tokac', '--check-only', '/sdk/work/consumer.tk'],
            'cmd': ['/sdk/bin/tokac', '--check-only', '/sdk/work/consumer.tk'],
            'cwd': '/sdk/work',
            'exit_code': 1,
            'stdout': '',
            'stderr': stderr_msg,
            'stdout_sha256': hashlib.sha256(b'').hexdigest(),
            'stderr_sha256': hashlib.sha256(stderr_msg.encode('utf-8')).hexdigest(),
            'execution_ms': 12.0,
            'ok': True,
            'result': 'pass',
            'expected_code': 'E0901',
            'artifact_absent': True,
            'signal': None,
            'termination': None,
            'error': None,
        }
        receipts.append(cmd_rec)
        return cmd_rec

    missing_iface_cmd = make_tki_neg('neg-tki-missing-iface', 'error[E0901]: missing interface\n')
    corrupt_iface_cmd = make_tki_neg('neg-tki-corrupt-iface', 'error[E0901]: corrupt interface\n')
    format6_iface_cmd = make_tki_neg(
        'neg-tki-format6-iface',
        'error[E0901]: Incompatible or stale interface file: colon_021_provider.tki (Interface format version mismatch (expected 7, got 6))\n',
    )
    lang020_iface_cmd = make_tki_neg(
        'neg-tki-lang020-iface',
        'error[E0901]: Incompatible or stale interface file: colon_021_provider.tki (Interface language_epoch mismatch (expected 0.21, got 0.20))\n',
    )
    legacy_hash_iface_cmd = make_tki_neg(
        'neg-tki-legacy-hash-iface',
        'error[E0901]: Incompatible or stale interface file: colon_021_provider.tki (Missing executable interface policy)\n',
    )
    unregistered_body_iface_cmd = make_tki_neg(
        'neg-tki-unregistered-body-iface',
        'error[E0901]: Incompatible or stale interface file: colon_021_provider.tki (Unregistered local body definition)\n',
    )

    for cid, exp_code in policy.NEG_021_CASES:
        err_msg = f'error[{exp_code}]: negative test rejection\n'
        err_sha = hashlib.sha256(err_msg.encode('utf-8')).hexdigest()
        empty_sha = hashlib.sha256(b'').hexdigest()
        receipts.append({
            'name': f'neg-{cid}-check-only',
            'argv': ['/sdk/bin/tokac', '--check-only', f'/sdk/work/{cid}.tk'],
            'cmd': ['/sdk/bin/tokac', '--check-only', f'/sdk/work/{cid}.tk'],
            'cwd': '/sdk/work',
            'exit_code': 1,
            'stdout': '',
            'stderr': err_msg,
            'stdout_sha256': empty_sha,
            'stderr_sha256': err_sha,
            'execution_ms': 10.0,
            'ok': True,
            'result': 'pass',
            'expected_code': exp_code,
            'artifact_absent': True,
            'signal': None,
            'termination': None,
            'error': None,
        })
        receipts.append({
            'name': f'neg-{cid}-compile-obj',
            'argv': ['/sdk/bin/tokac', '-c', f'/sdk/work/{cid}.tk', '-o', f'/sdk/work/{cid}.o'],
            'cmd': ['/sdk/bin/tokac', '-c', f'/sdk/work/{cid}.tk', '-o', f'/sdk/work/{cid}.o'],
            'cwd': '/sdk/work',
            'exit_code': 1,
            'stdout': '',
            'stderr': err_msg,
            'stdout_sha256': empty_sha,
            'stderr_sha256': err_sha,
            'execution_ms': 10.0,
            'ok': True,
            'result': 'pass',
            'expected_code': exp_code,
            'artifact_absent': True,
            'signal': None,
            'termination': None,
            'error': None,
        })
        receipts.append({
            'name': f'neg-{cid}-emit-llvm',
            'argv': ['/sdk/bin/tokac', '--emit-llvm', f'/sdk/work/{cid}.tk', '-o', f'/sdk/work/{cid}.ll'],
            'cmd': ['/sdk/bin/tokac', '--emit-llvm', f'/sdk/work/{cid}.tk', '-o', f'/sdk/work/{cid}.ll'],
            'cwd': '/sdk/work',
            'exit_code': 1,
            'stdout': '',
            'stderr': err_msg,
            'stdout_sha256': empty_sha,
            'stderr_sha256': err_sha,
            'execution_ms': 10.0,
            'ok': True,
            'result': 'pass',
            'expected_code': exp_code,
            'artifact_absent': True,
            'signal': None,
            'termination': None,
            'error': None,
        })

    for cid in policy.POS_021_CASES:
        empty_sha = hashlib.sha256(b'').hexdigest()
        receipts.append({
            'name': f'pos-{cid}-check-only',
            'argv': ['/sdk/bin/tokac', '--check-only', f'/sdk/work/{cid}.tk'],
            'cmd': ['/sdk/bin/tokac', '--check-only', f'/sdk/work/{cid}.tk'],
            'cwd': '/sdk/work',
            'exit_code': 0,
            'stdout': '',
            'stderr': '',
            'stdout_sha256': empty_sha,
            'stderr_sha256': empty_sha,
            'execution_ms': 20.0,
            'ok': True,
            'result': 'pass',
            'signal': None,
            'termination': None,
            'error': None,
        })
        receipts.append({
            'name': f'pos-{cid}-emit-llvm',
            'argv': ['/sdk/bin/tokac', '--emit-llvm', f'/sdk/work/{cid}.tk', '-o', f'/sdk/work/{cid}.ll'],
            'cmd': ['/sdk/bin/tokac', '--emit-llvm', f'/sdk/work/{cid}.tk', '-o', f'/sdk/work/{cid}.ll'],
            'cwd': '/sdk/work',
            'exit_code': 0,
            'stdout': '',
            'stderr': '',
            'stdout_sha256': empty_sha,
            'stderr_sha256': empty_sha,
            'execution_ms': 20.0,
            'ok': True,
            'result': 'pass',
            'signal': None,
            'termination': None,
            'error': None,
        })
        receipts.append({
            'name': f'pos-{cid}-compile-obj',
            'argv': ['/sdk/bin/tokac', '-c', f'/sdk/work/{cid}.tk', '-o', f'/sdk/work/{cid}.o'],
            'cmd': ['/sdk/bin/tokac', '-c', f'/sdk/work/{cid}.tk', '-o', f'/sdk/work/{cid}.o'],
            'cwd': '/sdk/work',
            'exit_code': 0,
            'stdout': '',
            'stderr': '',
            'stdout_sha256': empty_sha,
            'stderr_sha256': empty_sha,
            'execution_ms': 20.0,
            'ok': True,
            'result': 'pass',
            'signal': None,
            'termination': None,
            'error': None,
        })
        receipts.append({
            'name': f'pos-{cid}-binary-build',
            'argv': ['/sdk/bin/tokac', f'/sdk/work/{cid}.tk', '-o', f'/sdk/work/{cid}'],
            'cmd': ['/sdk/bin/tokac', f'/sdk/work/{cid}.tk', '-o', f'/sdk/work/{cid}'],
            'cwd': '/sdk/work',
            'exit_code': 0,
            'stdout': '',
            'stderr': '',
            'stdout_sha256': empty_sha,
            'stderr_sha256': empty_sha,
            'execution_ms': 25.0,
            'ok': True,
            'result': 'pass',
            'signal': None,
            'termination': None,
            'error': None,
        })
        receipts.append({
            'name': f'pos-{cid}-native-execution',
            'argv': [f'/sdk/work/{cid}'],
            'cmd': [f'/sdk/work/{cid}'],
            'cwd': '/sdk/work',
            'exit_code': 0,
            'stdout': '',
            'stderr': '',
            'stdout_sha256': empty_sha,
            'stderr_sha256': empty_sha,
            'execution_ms': 15.0,
            'ok': True,
            'result': 'pass',
            'signal': None,
            'termination': None,
            'error': None,
        })

    fmt_stdout = 'pub fn format_probe(a: i32) -> i32 {\n    auto b = 10:usize\n    return a + (b as i32)\n}\n'
    fmt_sha = hashlib.sha256(fmt_stdout.encode('utf-8')).hexdigest()
    for pname in ('pos-tokafmt-pass1', 'pos-tokafmt-pass2'):
        receipts.append({
            'name': pname,
            'argv': ['/sdk/bin/tokafmt', '/sdk/work/fmt_021_probe.tk'],
            'cmd': ['/sdk/bin/tokafmt', '/sdk/work/fmt_021_probe.tk'],
            'cwd': '/sdk/work',
            'exit_code': 0,
            'stdout': fmt_stdout,
            'stderr': '',
            'stdout_sha256': fmt_sha,
            'stderr_sha256': hashlib.sha256(b'').hexdigest(),
            'execution_ms': 10.0,
            'ok': True,
            'result': 'pass',
            'signal': None,
            'termination': None,
            'error': None,
        })

    vis_stdout = 'All 41 Stage 2/4.1 verification checks PASSED.\n'
    receipts.append({
        'name': 'pos-019-visibility-matrix',
        'argv': [sys.executable, '/sdk/test_019_stage2_visibility_sema.py', '--build-dir', '/sdk'],
        'cmd': [sys.executable, '/sdk/test_019_stage2_visibility_sema.py', '--build-dir', '/sdk'],
        'cwd': '/sdk/work',
        'exit_code': 0,
        'stdout': vis_stdout,
        'stderr': '',
        'stdout_sha256': hashlib.sha256(vis_stdout.encode('utf-8')).hexdigest(),
        'stderr_sha256': hashlib.sha256(b'').hexdigest(),
        'execution_ms': 50.0,
        'ok': True,
        'result': 'pass',
        'signal': None,
        'termination': None,
        'error': None,
    })

    conv_stdout = '60/60 convergence passed\n'
    receipts.append({
        'name': 'pos-compositional-convergence',
        'argv': [sys.executable, '/sdk/test_compositional_convergence.py', '--build-dir', '/sdk'],
        'cmd': [sys.executable, '/sdk/test_compositional_convergence.py', '--build-dir', '/sdk'],
        'cwd': '/sdk/work',
        'exit_code': 0,
        'stdout': conv_stdout,
        'stderr': '',
        'stdout_sha256': hashlib.sha256(conv_stdout.encode('utf-8')).hexdigest(),
        'stderr_sha256': hashlib.sha256(b'').hexdigest(),
        'execution_ms': 50.0,
        'ok': True,
        'result': 'pass',
        'signal': None,
        'termination': None,
        'error': None,
    })

    return {
        'schema': 'toka.0.21-candidate-controls',
        'version': 1,
        'result': 'pass',
        'candidate_revision': revision,
        'version_label': label,
        'target': target,
        'build_testing': False,
        'default_language_epoch': '0.21',
        'default_encap_epoch': '0.19',
        'interface_format_version': 7,
        'local_body_policy': 'checked-local-v2',
        'groups': ['G-021-colon-ascription-orthogonalization'],
        'fixtures_digest': policy.EXPECTED_021_FIXTURES_DIGEST,
        'control_script_name': 'test_0_21_candidate.py',
        'control_script_sha256': ctrl_sha,
        'four_tool_versions': {
            'tokac': f'tokac {ver}',
            'toka': f'toka {ver}',
            'tokafmt': f'tokafmt {ver}',
            'tokalsp': f'tokalsp {ver}',
        },
        'SDK_root': '/sdk',
        'source_hidden_tki': {
            'provider_format_version': 7,
            'provider_language_epoch': '0.21',
            'provider_encap_epoch': '0.19',
            'local_body_policy': 'checked-local-v2',
            'provider_tki_sha256': p_tki_sha,
            'provider_object_sha256': p_obj_sha,
            'consumed_tki_sha256': p_tki_sha,
            'consumed_object_sha256': p_obj_sha,
            'missing_interface_rejected': True,
            'corrupt_interface_rejected': True,
            'format6_interface_rejected': True,
            'lang020_interface_rejected': True,
            'legacy_hash_interface_rejected': True,
            'unregistered_body_rejected': True,
            'consumer_result': 'pass',
            'provider_source_present': False,
            'missing_interface_command': missing_iface_cmd,
            'corrupt_interface_command': corrupt_iface_cmd,
            'format6_interface_command': format6_iface_cmd,
            'lang020_interface_command': lang020_iface_cmd,
            'legacy_hash_interface_command': legacy_hash_iface_cmd,
            'unregistered_body_command': unregistered_body_iface_cmd,
        },
        'negative_controls': {
            'total': 12,
            'passed': 12,
            'modes': ['--check-only', '-c', '--emit-llvm'],
        },
        'positive_controls': {
            'total': 3,
            'passed': 3,
            'native_rc0': True,
        },
        'tokafmt_idempotence': {
            'passes': 2,
            'idempotent': True,
            'sha256': fmt_sha,
        },
        'visibility_matrix': {
            'total': 41,
            'passed': 41,
        },
        'compositional_convergence': {
            'total': 60,
            'passed': 60,
        },
        'counts': {
            'total_receipts': len(receipts),
            'passed': len(receipts),
            'failed': 0,
            'groups': {
                'version': 4,
                'source_hidden_tki': 7,
                'negative_controls': 36,
                'positive_controls': 15,
                'tokafmt_idempotence': 2,
                'visibility_matrix': 1,
                'compositional_convergence': 1,
            },
        },
        'receipts': receipts,
    }


def fixture(root,intel=False):
    targets=policy.CORE+(policy.OPTIONAL,) if intel else policy.CORE
    archives=root/'qualified';archives.mkdir(exist_ok=True);assets=root/'assets';assets.mkdir(exist_ok=True);zips=root/'zips';zips.mkdir(exist_ok=True);metadata=[];hashes={}
    for index,target in enumerate(targets):
        name='toka-%s-%s.tar.gz'%(TAG,target);body=('controlled fixture '+target).encode();directory=archives/('candidate-archive-'+target);directory.mkdir(exist_ok=True);(directory/name).write_bytes(body);(assets/name).write_bytes(body);hashes[name]=hashlib.sha256(body).hexdigest()
        packed=zips/(str(100+index)+'.zip')
        with zipfile.ZipFile(packed,'w') as archive:archive.writestr(name,body)
        metadata.append({'id':100+index,'name':'candidate-archive-'+target,'expired':False,'digest':'sha256:'+hashlib.sha256(packed.read_bytes()).hexdigest(),'workflow_run':{'id':21 if target==policy.OPTIONAL else 11,'head_sha':SHA}})
    (assets/'SHA256SUMS').write_text(''.join('%s  %s\n'%(hashes[name],name) for name in sorted(hashes)))
    optional=policy.not_run(SHA,TAG)
    if intel:optional.update(status='passed',reason='controlled positive optional receipt',validation_level='basic',receipt=basic(hashes['toka-'+TAG+'-macos-x64.tar.gz']))
    summary={'schema':'toka.release-qualification-summary','version':2,'candidate_revision':SHA,'version_label':TAG,'result':'pass','errors':[],'policy_id':policy.policy_id(TAG),'expected_targets':list(policy.CORE),'expected_core_targets':list(policy.CORE),'source_run_id':11,'source_run_attempt':1,'optional_targets':{'macos-x64':optional},
             **{key:[{'target':target,'result':result} for target in policy.CORE] for key,result in [('reports','pass'),('taskhandle_conformance','pass'),('restricted_cancellation_conformance','candidate-pass')]}}
    if TAG.startswith('v0.13.'):
        for row in summary['reports']:
            row['candidate_013']={'schema':'toka.0.13-candidate-controls','version':1,'result':'pass','candidate_revision':SHA,'version_label':TAG,'build_testing':False,'groups':['A1','B1','B1-boundaries','B1-relative','D1-D2']}
            if TAG != 'v0.13.0':
                row['r3_r5']=valid_r3_r5(SHA,TAG,row['target'])
    if TAG.startswith('v0.14.'):
        for row in summary['reports']:
            row['candidate_014']=valid_candidate_014(SHA,TAG,row['target'])
    if TAG.startswith('v0.15.'):
        for row in summary['reports']:
            row['candidate_015']=valid_candidate_015(SHA,TAG,row['target'])
    if TAG.startswith('v0.16.'):
        for row in summary['reports']:
            row['candidate_016']=valid_candidate_016(SHA,TAG,row['target'])
    if TAG.startswith('v0.17.'):
        for row in summary['reports']:
            row['candidate_017']=valid_candidate_017(SHA,TAG,row['target'])
    if TAG.startswith('v0.18.'):
        for row in summary['reports']:
            row['candidate_018']=valid_candidate_018(SHA,TAG,row['target'])
    if TAG.startswith('v0.19.'):
        for row in summary['reports']:
            row['candidate_019']=valid_candidate_019(SHA,TAG,row['target'])
    if TAG.startswith('v0.20.'):
        for row in summary['reports']:
            row['candidate_020']=valid_candidate_020(SHA,TAG,row['target'])
    if TAG.startswith('v0.21.'):
        for row in summary['reports']:
            row['candidate_021']=valid_candidate_021(SHA,TAG,row['target'])
    replay_receipts=[{'target':target,'result':'pass','archive_sha256':hashes['toka-%s-%s.tar.gz'%(TAG,target)],'candidate_revision':SHA,'version_label':TAG,'policy_id':policy.policy_id(TAG),'asset_source':'candidate_run','qualification_run_id':11,'qualification_run_attempt':1} for target in targets]
    if TAG.startswith('v0.13.') and TAG != 'v0.13.0':
        for r in replay_receipts:
            r['r3_r5']=valid_r3_r5(SHA,TAG,r['target'])
    if TAG.startswith('v0.14.'):
        for r in replay_receipts:
            r['candidate_014']=valid_candidate_014(SHA,TAG,r['target'])
    if TAG.startswith('v0.15.'):
        for r in replay_receipts:
            r['candidate_015']=valid_candidate_015(SHA,TAG,r['target'])
    if TAG.startswith('v0.16.'):
        for r in replay_receipts:
            r['candidate_016']=valid_candidate_016(SHA,TAG,r['target'])
    if TAG.startswith('v0.17.'):
        for r in replay_receipts:
            r['candidate_017']=valid_candidate_017(SHA,TAG,r['target'])
    if TAG.startswith('v0.18.'):
        for r in replay_receipts:
            r['candidate_018']=valid_candidate_018(SHA,TAG,r['target'])
    if TAG.startswith('v0.19.'):
        for r in replay_receipts:
            r['candidate_019']=valid_candidate_019(SHA,TAG,r['target'])
    if TAG.startswith('v0.20.'):
        for r in replay_receipts:
            r['candidate_020']=valid_candidate_020(SHA,TAG,r['target'])
    if TAG.startswith('v0.21.'):
        for r in replay_receipts:
            r['candidate_021']=valid_candidate_021(SHA,TAG,r['target'])
    documents={'summary':summary,'run':{'id':11,'run_attempt':1,'status':'completed','conclusion':'success','head_sha':SHA,'path':'.github/workflows/release.yml','event':'workflow_dispatch','repository':{'full_name':'tokalang/toka'},'head_repository':{'full_name':'tokalang/toka'}},
               'draft':{'tagName':TAG,'isDraft':True,'isPrerelease':False,'assets':[{'name':name} for name in [*hashes,'SHA256SUMS']]},'artifacts':{'artifacts':metadata},
               'optional_run':{'id':21,'run_attempt':2,'head_sha':SHA,'status':'completed','conclusion':'success','event':'workflow_dispatch','path':'.github/workflows/optional_macos_x64.yml'},
               'replay_run':{'id':12,'run_attempt':3,'status':'completed','conclusion':'success','event':'workflow_dispatch','path':'.github/workflows/qualified_artifact_replay.yml'},
               'replay':{'schema':'toka.qualified-artifact-replay-summary','version':2,'policy_id':policy.policy_id(TAG),'result':'pass','errors':[],'candidate_revision':SHA,'version_label':TAG,'qualification_run_id':11,'qualification_run_attempt':1,'replay_run_id':12,'replay_run_attempt':3,
                         'receipts':replay_receipts}}
    for name,value in documents.items():dump(root/(name+'.json'),value)
    a=argparse.Namespace(tag_name=TAG,candidate_sha=SHA,repository='tokalang/toka',qualification_run_id=11,replay_run_id=12,qualification_summary=root/'summary.json',qualification_run_json=root/'run.json',qualified_archives_dir=archives,draft_json=root/'draft.json',draft_assets_dir=assets,assets_dir=assets,qualification_artifacts_json=root/'artifacts.json',artifact_zips_dir=zips,optional_run_json=root/'optional_run.json',replay_run_json=root/'replay_run.json',replay_receipt=root/'replay.json')
    return a,documents


class Platforms(unittest.TestCase):
    def setUp(self):self.tmp=tempfile.TemporaryDirectory();self.root=Path(self.tmp.name)
    def tearDown(self):self.tmp.cleanup()
    def test_V01_three_core_and_explicit_not_run(self):
        a,d=fixture(self.root);self.assertEqual(policy.included_targets(d['summary'],SHA,TAG),policy.CORE);self.assertEqual(len(draft.validate(a)),3);self.assertEqual(promote.validate(a),[])
    def test_V02_core_missing_failed_dirty_and_sha(self):
        a,d=fixture(self.root)
        for key in ('reports','taskhandle_conformance','restricted_cancellation_conformance'):
            for mutation in ('missing','failed'):
                s=copy.deepcopy(d['summary'])
                if mutation=='missing':s[key].pop()
                else:s[key][0]['result']='fail'
                self.assertTrue(policy.summary_errors(s,SHA,TAG))
        self.assertTrue(policy.summary_errors(d['summary'],'b'*40,TAG))
        self.assertTrue(__import__('verify_release_qualification').report_errors(dict(report('linux-x64',SHA,TAG),source_dirty=True),SHA,TAG))
    def test_V03_failed_running_not_run_have_only_core(self):
        a,d=fixture(self.root)
        for state in ('failed','running','not_run'):
            d['summary']['optional_targets']['macos-x64']['status']=state;dump(a.qualification_summary,d['summary']);self.assertEqual(len(draft.validate(a)),3)
    def test_V04_verified_basic_intel_adds_one_package(self):
        a,d=fixture(self.root,True);self.assertEqual(len(draft.validate(a)),4);self.assertEqual(promote.validate(a),[])
    def test_V05_unvalidated_or_wrong_digest_intel_rejected(self):
        a,d=fixture(self.root,True)
        for mutation in ('receipt','digest','preview','version','cleanup'):
            s=copy.deepcopy(d['summary']);r=s['optional_targets']['macos-x64']['receipt']
            if mutation=='receipt':s['optional_targets']['macos-x64']['receipt']=None
            elif mutation=='digest':r['archive_sha256']='0'*64
            elif mutation=='preview':r['sdk_identity']['preview_composition']=True
            elif mutation=='version':r['sdk_identity']['version_label']='v0.11.0'
            else:r['checks'][-1]['cleanup']='failed'
            dump(a.qualification_summary,s)
            with self.assertRaises(ValueError):draft.validate(a)
    def test_V06_exact_assets_and_authenticated_archive_zip(self):
        a,d=fixture(self.root)
        original=(a.assets_dir/'SHA256SUMS').read_bytes();(a.assets_dir/'extra.txt').write_text('unexpected')
        with self.assertRaises(ValueError):draft.validate(a)
        (a.assets_dir/'extra.txt').unlink();d['draft']['assets'].append(d['draft']['assets'][0]);dump(a.draft_json,d['draft'])
        with self.assertRaises(ValueError):draft.validate(a)
        d['draft']['assets'].pop();dump(a.draft_json,d['draft']);packed=next(a.artifact_zips_dir.glob('*.zip'));packed.write_bytes(b'tampered')
        with self.assertRaises(ValueError):draft.validate(a)
    def test_V09_legacy_four_targets_and_intel_replay_unchanged(self):
        import test_release_promotion as legacy
        a,d=legacy.fixture(self.root);self.assertEqual(promote.validate(a),[]);d['receipt']['target']='macos-arm64';legacy.write_json(a.replay_receipt,d['receipt']);self.assertTrue(promote.validate(a));self.assertEqual(policy.core_targets('v0.11.0'),policy.LEGACY)
    def test_V10_attempt_policy_source_and_replay_bytes(self):
        a,d=fixture(self.root)
        for document,key,value in [('run','run_attempt',2),('summary','policy_id','forged'),('replay','qualification_run_attempt',2),('replay','replay_run_attempt',4),('replay','candidate_revision','b'*40)]:
            changed=copy.deepcopy(d[document]);changed[key]=value;dump(self.root/(document+'.json'),changed);self.assertTrue(promote.validate(a));dump(self.root/(document+'.json'),d[document])
        d['replay']['receipts'][0]['archive_sha256']='0'*64;dump(a.replay_receipt,d['replay']);self.assertTrue(promote.validate(a))
    def test_V11_basic_recipe_all_outcomes_and_preview_not_admitted(self):
        state=policy.not_run(SHA,TAG);state.update(status='passed',validation_level='basic',receipt=basic('1'*64));self.assertEqual(policy.optional_errors(state,SHA,TAG),[])
        for index in range(len(policy.CHECKS)):
            changed=copy.deepcopy(state);changed['receipt']['checks'][index]['result']='fail';self.assertTrue(policy.optional_errors(changed,SHA,TAG))
        changed=copy.deepcopy(state);changed['receipt']['schema']='toka.sdk-basic-control';self.assertTrue(policy.optional_errors(changed,SHA,TAG))
    def test_P2_missing_dependency_and_tool_versions_rejected(self):
        state=policy.not_run(SHA,TAG);state.update(status='passed',validation_level='basic',receipt=basic('1'*64))
        for fault in ('missing_dependency','changed_lock','wrong_node','empty_graph','missing_formatter','wrong_lsp'):
            changed=copy.deepcopy(state);r=changed['receipt']
            if fault=='missing_dependency':r.pop('dependencies')
            elif fault=='changed_lock':r['dependencies']['lock_sha256_after']='0'*64
            elif fault=='wrong_node':r['dependencies']['package_node_id']='pkg-v1-'+'0'*64
            elif fault=='empty_graph':r['checks'][-1]['facts']['dependency_nodes']=[]
            elif fault=='missing_formatter':r['sdk_identity']['tools'].pop('tokafmt')
            else:r['sdk_identity']['tools']['tokalsp']['version']='0.11.0'
            self.assertTrue(policy.optional_errors(changed,SHA,TAG),fault)
    def test_P2_wrong_test_phases_rejected(self):
        state=policy.not_run(SHA,TAG);state.update(status='passed',validation_level='basic',receipt=basic('1'*64))
        for fault in ('compile_failed','compile_timeout','not_started','wrong_run_exit','unfinished_report','wrong_test_id','wrong_pass_result'):
            changed=copy.deepcopy(state);checks={c['name']:c for c in changed['receipt']['checks']};f=checks['test_timeout' if fault=='compile_timeout' else 'test_fail']['facts']
            if fault=='compile_failed':f['test_result']='compile_failed';f['compile_link']['exit_code']=1;f['run']['state']='not_started'
            elif fault=='compile_timeout':f['compile_link'].update(state='aborted',exit_code=None,signal=15);f['run'].update(state='not_started',process=None)
            elif fault=='not_started':f['run']['process']=None
            elif fault=='wrong_run_exit':f['run']['exit_code']=8
            elif fault=='unfinished_report':f['finalized']=False
            elif fault=='wrong_test_id':f['test_id']='tests/other.tk'
            else:checks['test_pass']['facts']['test_result']='not_run'
            self.assertTrue(policy.optional_errors(changed,SHA,TAG),fault)
    def test_V12_unknown_missing_or_false_optional_status(self):
        a,d=fixture(self.root)
        for status in ('unknown',None,True):
            s=copy.deepcopy(d['summary']);s['optional_targets']['macos-x64']['status']=status;self.assertTrue(policy.summary_errors(s,SHA,TAG))
        s=copy.deepcopy(d['summary']);s.pop('optional_targets');self.assertTrue(policy.summary_errors(s,SHA,TAG))
    def test_V01_V02_actual_qualification_cli_core_and_legacy(self):
        for label,targets in [(TAG,policy.CORE),('v0.11.0',policy.LEGACY)]:
            evidence=self.root/label;evidence.mkdir()
            for target in targets:
                dump(evidence/('release-gate-'+target+'.json'),report(target,SHA,label))
                dump(evidence/('taskhandle-lifecycle-conformance-'+target+'.json'),{'schema':'toka.taskhandle-lifecycle-conformance','version':1,'candidate_revision':SHA,'result':'pass','contract':{'schema':'toka.taskhandle-lifecycle','version':2,'path':'spec/taskhandle_lifecycle.v2.json','canonical_sha256':'b'*64},'evidence':[{'result':'pass'}]})
                dump(evidence/('toka-restricted-cancellation-'+target+'.json'),cancellation_receipt(SHA))
            output=evidence/'summary.json';argv=[sys.executable,str(ROOT/'tools/scripts/verify_release_qualification.py'),'--evidence-dir',str(evidence),'--revision',SHA,'--version-label',label,'--source-run-id','11','--source-run-attempt','1','--output',str(output)]
            child=subprocess.run(argv,capture_output=True);self.assertEqual(child.returncode,0,child.stderr);summary=json.loads(output.read_text());self.assertEqual(summary['expected_targets'],list(targets));self.assertEqual(summary['version'],2 if label==TAG else 1)
            (evidence/'release-gate-linux-x64.json').unlink();self.assertNotEqual(subprocess.run(argv,capture_output=True).returncode,0)
    def test_V06_actual_asset_cli_checksums_and_optional_digest(self):
        a,d=fixture(self.root,True);argv=[sys.executable,str(ROOT/'tools/scripts/verify_release_assets.py'),'--assets-dir',str(a.assets_dir),'--version-label',TAG,'--qualification-summary',str(a.qualification_summary),'--require-checksums']
        child=subprocess.run(argv,capture_output=True);self.assertEqual(child.returncode,0,child.stderr)
        (a.assets_dir/('toka-'+TAG+'-macos-x64.tar.gz')).write_bytes(b'wrong actual bytes');self.assertNotEqual(subprocess.run(argv,capture_output=True).returncode,0)


if __name__=='__main__':unittest.main()
