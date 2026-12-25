#!/usr/bin/env python3
"""Rechecked interface bodies must be the bodies that actually execute."""
import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--build-dir', required=True)
    args = parser.parse_args()
    tokac = Path(args.build_dir).resolve() / 'bin/tokac'
    env = dict(os.environ, TOKA_LIB=str(ROOT / 'lib'))
    with tempfile.TemporaryDirectory(prefix='toka-local-interface-') as temporary:
        work = Path(temporary)
        extra_objects = []

        def write_interface(text):
            # Edited interface bodies remain a valid replay surface so the
            # test reaches executable-body and source checks. Integrity
            # rejection is covered by separate negative fixtures.
            _, separator, declarations = text.partition('\n\n')
            assert separator, text
            digest = 14695981039346656037
            for byte in ('// @local_body_policy checked-local-v2\n// @language_epoch 0.21\n// @encap_epoch 0.19\n' + declarations).encode('utf-8'):
                digest = ((digest ^ byte) * 1099511628211) & ((1 << 64) - 1)
            text, count = re.subn(
                r'(?m)^// @meta replay_surface_hash: [0-9a-f]{16}$',
                f'// @meta replay_surface_hash: {digest:016x}', text)
            assert count == 1, text
            (work/'lib.tki').write_text(text)

        def run(command, expected=0):
            result = subprocess.run(list(map(str, command)), cwd=work, env=env,
                                    text=True, capture_output=True, timeout=90)
            assert result.returncode == expected, (command, result.returncode, result.stdout, result.stderr)
            return result

        def provider(source):
            (work/'lib.tk').write_text(source)
            run([tokac, '-c', '--emit-interface', 'lib.tk', '-o', 'lib.o'])
            interface = (work/'lib.tki').read_text()
            assert 'local_body_policy: checked-local-v2' in interface, interface
            (work/'lib.tk').unlink()
            return interface

        def check(source, expected=0, diagnostic=None, result=0):
            provider_object = (work/'lib.o').read_bytes()
            (work/'main.tk').write_text(source)
            normal = run([tokac, '--check-only', 'main.tk'], expected)
            shadow = run([tokac, '--check-only', '--non-call-transfer-shadow=json', 'main.tk'], expected)
            assert normal.stderr == shadow.stderr, (normal.stderr, shadow.stderr)
            for flags, name in [(['-c'], 'main.o'), (['--emit-llvm'], 'main.ll')]:
                output = work/name
                output.unlink(missing_ok=True)
                compile_result = run([tokac, *flags, 'main.tk', '-o', name], expected)
                if diagnostic:
                    assert diagnostic in compile_result.stderr, compile_result.stderr
                assert output.exists() == (expected == 0)
            if diagnostic:
                assert diagnostic in normal.stderr, normal.stderr
            if expected == 0:
                run([tokac, 'main.tk', 'lib.o', *extra_objects, '-o', 'main'])
                run([work/'main'], result)
            assert (work/'lib.o').read_bytes() == provider_object, 'consumer changed provider object'

        factory = '''fn increment(value: i32) -> i32 { return value + 1 }
pub fn make() -> fn(i32) -> i32 {
    return { value => increment(value) }:fn(i32) -> i32
}
'''
        consumer = 'import ./lib::{make}\nfn main() -> i32 { auto callback = make(); return callback(4) }\n'
        original = provider(factory)
        check(consumer, result=5)
        assert re.search(r'define internal .*@.*make', (work/'main.ll').read_text())
        assert 'value + 1' in original
        changed = original.replace('value + 1', 'value + 10')
        write_interface(changed)
        check(consumer, result=14)  # old provider object still implements +1
        run([tokac, 'main.tk', '-o', 'without-provider'])
        run([work/'without-provider'], 14)
        print('PASS checked helper/factory executes despite old provider', flush=True)

        write_interface(re.sub(r'^// @meta local_body_(policy|definitions):.*\n', '', original, flags=re.M))
        check(consumer, 1, 'E0901')
        write_interface(original.replace('checked-local-v2', 'checked-local-unsupported'))
        check(consumer, 1, 'E0901')
        current_version = re.search(
            r'(?m)^// @meta compiler_version: ([^\n]+)$', original).group(1)
        write_interface(original.replace(
            f'compiler_version: {current_version}',
            'compiler_version: stale-test-version'))
        check(consumer, 1, 'E0901')
        write_interface(re.sub(r'local_body_definitions: .*', 'local_body_definitions: f/999', original))
        check(consumer, 1, 'Invalid executable interface definition')
        # Do not accept a declaration in place of the helper used for checking.
        missing = re.sub(r'(fn increment\([^\n]+) \{[^}]+\}', r'\1', original)
        assert missing != original
        write_interface(missing)
        check(consumer, 1, 'Invalid executable interface definition')
        # Valid root association cannot cover its now bodyless helper.
        write_interface(re.sub(r'local_body_definitions: .*', 'local_body_definitions: f/1', missing))
        check(consumer, 1, 'executable interface dependency')
        write_interface(original.replace('value + 1', 'increment(value)'))
        check(consumer, 1, 'executable interface dependency')
        write_interface(original.replace('value + 1', 'true'))
        check(consumer, 1, 'E0408')
        write_interface(original)
        check('import ./lib::{make}\nfn main() -> i32 { auto identity = make; return 0 }\n',
              1, 'function identity is not remapped')
        print('PASS policy/helper/identity fail-closed', flush=True)

        generic = provider('''pub fn make<T>(unused: T) -> fn(i32) -> i32 {
    return { value => value + 1 }:fn(i32) -> i32
}
pub fn prime() -> i32 { auto callback = make(0:i32); return callback(4) }
''')
        assert generic.count('value + 1') == 1
        write_interface(generic.replace('value + 1', 'value + 10'))
        check('import ./lib::{make}\nfn main() -> i32 { auto callback = make(0:i32); return callback(4) }\n', result=14)
        ir = (work/'main.ll').read_text()
        assert re.search(r'define internal .*@__toka_gfn_', ir), ir
        assert not re.search(r'define linkonce_odr .*@__toka_gfn_', ir), ir
        print('PASS qualified generic instance is local despite primed provider', flush=True)

        generic_method = provider('''pub shape Factory<T>(pub seed: T)
impl<T> Factory<T> {
    pub fn make(self) -> fn(i32) -> i32 { return { value => value + 1 }:fn(i32) -> i32 }
}
pub fn prime() -> i32 {
    auto factory = Factory<i32>(seed = 0)
    auto callback = factory.make()
    return callback(4)
}
''')
        assert generic_method.count('value + 1') == 1
        write_interface(generic_method.replace('value + 1', 'value + 10'))
        check('''import ./lib::{Factory}
fn main() -> i32 {
    auto factory = Factory<i32>(seed = 0)
    auto callback = factory.make()
    return callback(4)
}
''', result=14)
        method_definitions = [line for line in (work/'main.ll').read_text().splitlines()
                              if line.startswith('define ') and '_make(' in line]
        assert method_definitions and all(line.startswith('define internal ') for line in method_definitions), method_definitions
        print('PASS generic impl clone preserves executable definition origin', flush=True)

        (work/'counter.c').write_text('static int drops; void record_drop(int n) { drops += n; } int drop_count(void) { return drops; }\n')
        run(['cc', '-c', 'counter.c', '-o', 'counter.o'])
        extra_objects.append('counter.o')
        drop_factory = '''import core/traits::{@Encap}
extern fn record_drop(value: i32) -> void
shape Token(pub id: i32)
impl Token@Encap { fn drop(self#) { record_drop(1) } }
pub fn make() -> dyn fn() -> i32 {
    auto token = Token(id = 7)
    return { [cede token] => token.id }:dyn fn() -> i32
}
'''
        original = provider(drop_factory)
        check('''import ./lib::{make}
extern fn drop_count() -> i32
fn main() -> i32 {
    {
        auto callback = make()
        auto copied = callback
        assert(callback() == 7 && copied() == 7, "shared capture live")
    }
    return drop_count()
}
''', result=1)
        assert 'record_drop(1)' in original
        write_interface(original.replace('record_drop(1)', 'record_drop(2)'))
        check((work/'main.tk').read_text(), result=2)
        print('PASS exact capture cleanup uses checked drop body', flush=True)

        enum_base = '''import core/traits::{@Encap}
extern fn record_drop(value: i32) -> void
pub shape Token(pub id: i32)
impl Token@Encap { fn drop(self#) { record_drop(1) } }
'''
        enum_consumer = '''import ./lib::{Token, Bundle, take}
import std/task::{block_on}
extern fn drop_count() -> i32
fn main() -> i32 {
    auto token = Token(id = 5)
    auto bundle = Bundle::Pair(cede token, 0)
    auto task = take(cede bundle)
    assert(block_on(task) == 7, "task result")
    return drop_count()
}
'''
        original = provider(enum_base + '''pub shape Bundle(Pair(Token, i32) | Empty)
pub fn take(cede bundle: Bundle) -> async i32 { cede bundle; return 7 }
''')
        assert 'record_drop(1)' in original, original  # exporter must retain the nested drop
        definitions = re.search(r'^// @meta local_body_definitions: (.+)$', original, re.M).group(1).split(',')
        assert 'i/0/0' in definitions, definitions
        check(enum_consumer, result=1)
        changed = original.replace('record_drop(1)', 'record_drop(2)')
        write_interface(changed)
        check(enum_consumer, result=2)
        ir = (work/'main.ll').read_text()
        assert re.search(r'define internal .*@.*_drop\(', ir), ir
        # Retained body without association must not call the old provider.
        unassociated = re.sub(r'local_body_definitions: .*',
                             'local_body_definitions: ' + ','.join(x for x in definitions if x != 'i/0/0'), changed)
        write_interface(unassociated)
        check(enum_consumer, 1, 'Missing executable interface policy or definitions')
        bodyless, count = re.subn(r'(fn drop\([^\n]+) \{[^}]+\}', r'\1', changed)
        assert count == 1
        write_interface(bodyless)
        check(enum_consumer, 1, 'Invalid executable interface definition')
        write_interface(re.sub(r'local_body_definitions: .*',
                                         'local_body_definitions: f/0', bodyless))
        check(enum_consumer, 1, 'executable interface dependency')
        write_interface(changed)
        check(enum_consumer.replace('Bundle::Pair(cede token, 0)', 'Bundle::Empty()')
              .replace('    auto token = Token(id = 5)\n', ''), result=0)
        print('PASS multi-payload enum checked drop, Empty, missing body/association', flush=True)

        original = provider(enum_base + '''pub shape Bundle(Pair(Token, Token) | Empty)
pub fn take(cede bundle: Bundle) -> async i32 { cede bundle; return 7 }
''')
        write_interface(original.replace('record_drop(1)', 'record_drop(2)'))
        check(enum_consumer.replace('    auto bundle', '    auto second = Token(id = 6)\n    auto bundle')
              .replace('Bundle::Pair(cede token, 0)', 'Bundle::Pair(cede token, cede second)'), result=4)
        print('PASS both enum payload slots clean exactly once', flush=True)

        original = provider(enum_base + '''pub shape Bundle<A, B>(Pair(A, B) | Empty)
pub shape Envelope(pub contents: Bundle<^Token, ~Token>)
pub fn take(cede value: Envelope) -> async i32 { cede value; return 7 }
''')
        assert 'record_drop(1)' in original
        write_interface(original.replace('record_drop(1)', 'record_drop(2)'))
        check('''import ./lib::{Token, Bundle, Envelope, take}
import std/task::{block_on}
extern fn drop_count() -> i32
fn main() -> i32 {
    {
        auto ^first = new Token(id = 1)
        auto ~second = new Token(id = 2)
        auto ~other = ~second
        auto pair = Bundle<^Token, ~Token>::Pair(cede ^first, cede ~second)
        auto outer = Envelope(contents = cede pair)
        auto task = take(cede outer)
        assert(block_on(task) == 7, "nested task")
        assert(drop_count() == 2 && other.id == 2, "shared survivor remains live")
    }
    return drop_count()
}
''', result=4)
        print('PASS nested enum unique/shared physical payloads and surviving owner', flush=True)

        original = provider(enum_base + '''pub shape Bundle<A, B>(Pair(A, B) | Empty)
pub fn take(value: Bundle<&Token, *Token>) -> async i32 { return 7 }
''')
        assert 'record_drop(1)' not in original, original  # no pointee cleanup dependency
        check('''import ./lib::{Token, Bundle, take}
import std/task::{block_on}
extern fn drop_count() -> i32
fn main() -> i32 {
    {
        auto owner = Token(id = 9)
        {
            auto *pointer = unsafe (&owner as *Token)
            auto views = Bundle<&Token, *Token>::Pair(&owner, *pointer)
            auto task = take(views)
            assert(block_on(task) == 7, "borrowed task")
        }
        assert(drop_count() == 0 && owner.id == 9, "views do not destroy pointee")
    }
    return drop_count()
}
''', result=1)
        print('PASS nested raw/reference payloads require no pointee drop association', flush=True)

        # Current actual arguments, not the dependency ceiling or task frame,
        # select the returned view. The first owner may be cleaned up first.
        original = provider('pub fn second(first: str, value: str) -> async str <- value { return value }\n')
        prefix = '''import ./lib::{second}
import std/task::{block_on}
fn wait_value<T>(task: TaskHandle<T>) -> T <- task {
    auto result = task.wait
    return cede result
}
'''
        check(prefix + '''
fn relay(input: str) -> str <- input {
    auto unrelated = string::from("unrelated")
    auto task = second(unrelated.as_view(), input)
    return wait_value(task)
}
fn main() -> i32 {
    auto a = string::from("first")
    auto b = string::from("second")
    auto x = relay(a.as_view())
    auto y = relay(b.as_view())
    assert(x.equals("first") && y.equals("second"), "actual source survives task cleanup")
    return 0
}
''')
        check(prefix + '''
fn escape(input: str) -> str <- input {
    auto good = second("unused", input)
    auto first = wait_value(good)
    auto owner = string::from("local")
    auto bad = second(input, owner.as_view())
    return wait_value(bad)
}
fn main() -> i32 { return 0 }
''', 1, 'E0455')
        write_interface(original.replace('return value', 'auto owner = string::from("frame"); return owner.as_view()'))
        check(prefix + 'fn main() -> i32 { return 0 }\n', 1, 'E0455')
        print('PASS task external-source/cache mapping and frame escape refusal', flush=True)

        provider('''auto counter# = 0:i32
pub fn make() -> fn(i32) -> i32 {
    counter += 1
    return { value => value + 1 }:fn(i32) -> i32
}
''')
        check(consumer, 1, 'E0402')
        print('PASS missing private global is refused, not copied', flush=True)


if __name__ == '__main__':
    main()
