#!/usr/bin/env python3
"""Check synchronous borrowed dyn formation, calls and the lowering boundary."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[2]
BASELINE = ROOT / "tests/semantics/dyn_baseline"
MAIN = "\nfn main() -> i32 { return 0 }\n"
READ = """trait @Read {
    type Item
    pub fn read(self#) -> Item
    pub fn size(self) -> i32
}
shape Reader(value: i32)
impl Reader@Read {
    type Item = i32
    pub fn read(self#) -> Item { return self.value }
    pub fn size(self) -> i32 { return self.value }
}
alias View = dyn @Read<Item = i32>
"""
MUT = "fn consume(r#: View) -> i32 { return r#.read() }\n"
SHARED = "fn inspect(r: View) -> i32 { return r.size() }\n"
PROVIDER = """pub trait @Reader {
    type Item
    pub fn read(self) -> Item
    fn secret(self) -> Item
}
pub shape Box(pub n: i32)
impl Box@Reader {
    type Item = i32
    pub fn read(self) -> Item { return self.n }
    fn secret(self) -> Item { return self.n }
}
"""


BINDINGS = {
    # Spelling, expected diagnostic and the token that owns the primary range.
    "binding unknown": ("Miss=i32", "E0617", "Miss"),
    "binding duplicate": ("Item=i32, Item=u8", "E0617", "Item=u8"),
    "binding positional": ("i32", "E0617", "i32"),
    "binding hole": ("Item=_", "E0617", "_>"),
    "binding undefined": ("Item=Unbound", "E0463", "Unbound"),
    "binding value permission": ("Item=i32#", "E0496", "i32#"),
    "binding handle permission": ("Item=&i32#", "", ""),
}


def cases():
    for name, (binding, code, _) in BINDINGS.items():
        yield name, READ + "fn f(_x: dyn @Read<" + binding + ">) {}" + MAIN, code
    for fixture in ("associated_type", "generic_trait", "generic_method", "async_param",
                    "cross_module_private_method"):
        path = ROOT / "tests/fail" / ("dyn_trait_" + fixture + ".tk")
        yield fixture, path.read_text(), "E0437" if fixture == "cross_module_private_method" else "E0617"
    for name, expected, actual in (("raw identity", "*Node", "?Node"),
                                   ("reference permission", "&Node", "&Node#"),
                                   ("no numeric widening", "i32", "i8")):
        yield name, READ + "shape Node(v:i32)\nfn use(_x: dyn @Read<Item=" + expected + ">) {}\n" + (
            "fn f(x:dyn @Read<Item=" + actual + ">) { use(x) }") + MAIN, "E04571"
    yield "per item", ("trait @Slot { per type Item }\n"
                       "fn f(_x: dyn @Slot<Item=i32>) {}" + MAIN), "E0617"
    yield "no result ascription", READ + "fn f(x:View) -> i32 { return x.size():i32 }" + MAIN, "E0497"
    rollback = ROOT / "tests/semantics/stage1_dynamic_trait_cede/rejected_expression_receiver_restores_source.tk"
    yield "expression receiver rollback", rollback.read_text(), "E04509"
    yield "complete binding", (BASELINE / "complete_binding.tk").read_text(), ""
    yield "real call", (BASELINE / "bound_call.tk").read_text(), ""
    yield "consuming receiver", (BASELINE / "cede_receiver.tk").read_text(), "E0617"
    yield "bound return", (BASELINE / "bound_return.tk").read_text(), "E0406"
    for name, body, code in (
        ("shared receiver", SHARED, ""),
        ("writable receiver", MUT, ""),
        ("parenthesized", "fn f(r: View) -> i32 { return (r).size() }", ""),
        ("read-only", "fn f(r: View) -> i32 { return r.read() }", "E0443"),
        ("no promotion", "fn f(r: View) -> i32 { return r#.read() }", "E0443"),
        ("missing receiver marker", "fn f(r#: View) -> i32 { return r.read() }", "E0443"),
        ("write", MUT + "fn f(x#: Reader) -> i32 { return consume(x#) }", ""),
        ("warn", MUT + "fn f(x#: Reader) -> i32 { return consume(x) }", "W0408"),
        ("unexpected marker", SHARED + "fn f(x#: Reader) -> i32 { return inspect(x#) }", "E04635"),
        ("read-only source", MUT + "fn f(x: Reader) -> i32 { return consume(x#) }", "E04571"),
        ("shared forward", SHARED + "fn f(x: View) -> i32 { return inspect(x) }", ""),
        ("write forward", MUT + "fn f(x#: View) -> i32 { return consume(x#) }", ""),
        ("no upgrade", MUT + "fn f(x: View) -> i32 { return consume(x#) }", "E04571"),
        ("short reborrow", SHARED + """fn f(x#: View) -> i32 {
    auto n = inspect(x)
    return n + x#.read()
}""", ""),
        ("binding mismatch", SHARED + "fn f(x: dyn @Read<Item=u8>) -> i32 { return inspect(x) }", "E04571"),
        ("wrong result", "fn f(x: View) -> bool { return x.size() }", "E0408"),
        ("overlap", "fn use(a#: View, b: View) -> i32 { return a#.read() + b.size() }\n"
                    "fn f(x#: Reader) -> i32 { return use(x#, x) }", "E0475"),
        ("member overlap", """shape Host()
impl Host {
    fn use(self, a#: View, b: View) -> i32 { return a#.read() + b.size() }
}
fn f(h: Host, x#: Reader) -> i32 { return h.use(x#, x) }""", "E0475"),
        ("independent fields", """shape Pair(a#: Reader, b: Reader)
fn use(a#: View, b: View) -> i32 { return a#.read() + b.size() }
fn f(x#: Pair) -> i32 { return use(x.a, x.b) }""", "W0408"),
        ("existing loan", MUT + "fn f(x#: Reader) -> i32 { auto &b = &x\n return consume(x#) + b.size() }", "E0475"),
        ("raw access", SHARED + "fn f(*x: Reader) -> i32 { return inspect(x) }", "E0625"),
        ("field", "shape Holder(v: View)", "E0406"),
        ("tuple", "alias Bad = (i32,View)", "E0406"),
        ("inferred record", "fn f(r: View) { auto x = (v = r, ok = true) }", "E0406"),
        ("inferred array", "fn f(r: View) { auto x = [r,r] }", "E0406"),
        ("repeated array", "fn f(r: View) { auto x = [r;2] }", "E0406"),
        ("global", "const BAD: View = 0", "E0406"),
        ("strong alias", "type Bad = View", "E0406"),
        ("function type", "alias Bad = fn(View)->i32", "E0406"),
        ("unknown trait", "alias Blind = dyn @Missing", "E0463"),
        ("capture", "fn f(r: View) { auto c = { => r.size() } }", "E0406"),
        ("local", "fn f(r: View) { auto x = r }", "E0406"),
        ("cast", "fn f(r: Reader) { auto x = r as View }", "E0406"),
        ("async", "fn f(r: View) -> async i32 { return r.size() }", "E0406"),
        ("wrapper", "fn f(&r: View) {}", "E0406"),
        ("raw wrapper", "fn f(*r: View) {}", "E0406"),
        ("nullable wrapper", "fn f(?r: View) {}", "E0406"),
        ("unique wrapper", "fn f(^r: View) {}", "E0406"),
        ("shared wrapper", "fn f(~r: View) {}", "E0406"),
        ("init", "fn f(init r: View) {}", "E0406"),
        ("owning", "fn f(cede r: View) {}", "E0406"),
        ("item alias", "alias Bad = dyn @Read<Item=View>", "E0406"),
        ("nested item alias", "fn f(r: dyn @Read<Item=[View;2]>) {}", "E0406"),
        ("item substitution", "alias Wrap<T> = dyn @Read<Item=T>\nfn f(r: Wrap<View>) {}", "E0406"),
        ("alias shadow", "alias T = View\nfn f<T>(x:T) -> T { return x }", ""),
        ("alias chain", "alias A<T> = dyn @Read<Item=T>\nalias V = A<i32>\nshape Holder(v: V)", "E0406"),
    ):
        yield name, READ + body + MAIN, code
    for name, body, code in (
        ("write", "fn f(r#: A<i32>) -> i32 { return r#.read() }", ""),
        ("forward", "fn f(r#: A<i32>) -> i32 { return consume(r#) }", ""),
        ("read", "fn f(r: A<i32>) -> i32 { return inspect(r) }", ""),
        ("downgrade", "fn f(r#: A<i32>) -> i32 { return inspect(r) }", ""),
        ("no marker", "fn f(r#: A<i32>) -> i32 { return r.read() }", "E0443"),
        ("no authority", "fn f(r: A<i32>) -> i32 { return r#.read() }", "E0443"),
        ("no promotion", "fn f(r: A<i32>) -> i32 { return consume(r#) }", "E04571"),
        ("wrong item", "fn f(r#: A<u8>) -> i32 { return consume(r#) }", "E04571"),
    ):
        yield "generic alias " + name, READ + MUT + SHARED + "alias A<T> = dyn @Read<Item=T>\n" + body + MAIN, code
    projected = "dyn @Read<Item=Reader@Read::Item>"
    for name, body, code in (
        ("concrete", "fn use(r: P) -> i32 { return r.size() }\n"
                     "fn f(r: Reader) -> i32 { return use(r) }", ""),
        ("forward", "fn f(r: P) -> i32 { return inspect(r) }", ""),
        ("reverse", "fn use(r: P) -> i32 { return r.size() }\n"
                    "fn f(r: View) -> i32 { return use(r) }", ""),
        ("different", "fn use(r: P) -> i32 { return r.size() }\n"
                      "fn f(r: dyn @Read<Item=u8>) -> i32 { return use(r) }", "E04571"),
        ("nested", "fn use(r: dyn @Read<Item=[i32;2]>) -> i32 { return r.size() }\n"
                   "fn f(r: dyn @Read<Item=[Reader@Read::Item;2]>) -> i32 { return use(r) }", ""),
        ("unknown member", "fn f(_r: dyn @Read<Item=Reader@Read::Absent>) {}", "E0615"),
        ("unknown trait", "fn f(_r: dyn @Read<Item=Reader@NoSuch::Item>) {}", "E0463"),
        ("missing impl", "shape Other()\nfn f(_r: dyn @Read<Item=Other@Read::Item>) {}", "E0615"),
        ("deferred", "fn get<T>(r: dyn @Read<Item=T@Read::Item>) -> i32 { return r.size() }\n"
                     "fn f(r: Reader) -> i32 { return get<Reader>(r) }", ""),
        ("unbound specialization", "shape Other()\n"
             "fn get<T>(r: dyn @Read<Item=T@Read::Item>) -> i32 { return r.size() }\n"
             "fn f(r: View) -> i32 { return get<Other>(r) }", "E0615"),
        ("different binders", "alias A<T> = dyn @Read<Item=T@Read::Item>\n"
             "fn get<U>(r: A<U>) -> i32 { return r.size() }\n"
             "fn f(r: View) -> i32 { return get<Reader>(r) }", ""),
        ("generic subject", "trait @Source { type Value }\nshape Holder<T>(n: T)\n"
             "impl<T> Holder<T>@Source { type Value = T }\n"
             "fn get<T>(r: dyn @Read<Item=Holder<T>@Source::Value>) -> i32 { return inspect(r) }\n"
             "fn f(r: View) -> i32 { return get<i32>(r) }", ""),
        ("unbound alias", "shape Other()\nalias A<T> = dyn @Read<Item=T@Read::Item>\n"
                          "fn f(_r: A<Other>) {}", "E0615"),
    ):
        yield "projection " + name, READ + SHARED + "alias P = " + projected + "\n" + body + MAIN, code
    for actual, code in (("i32", ""), ("u8", "E04571")):
        yield "specialize " + actual, READ + """
fn get<T>(r: dyn @Read<Item=T>) -> i32 { return r.size() }
fn f(r: Reader) -> i32 { return get<""" + actual + ">(r) }" + MAIN, code
    for protocol in ("Copy", "Encap", "Callable", "PlaceIterator"):
        binding = {"Callable": "<Output=u8>", "PlaceIterator": "<Item=u8>"}.get(protocol, "")
        yield protocol, ("import core/traits::{@" + protocol + " as Protocol}\n"
                         "fn f(_x: dyn @Protocol" + binding + ") {}" + MAIN), "E0617"
    for name, method in (("no self", "fn create() -> i32"),
                         ("hidden cede", "fn finish(cede self) -> i32"),
                         ("nested Self", "fn other(self) -> [Self;2]")):
        yield name, ("trait @Bad {\n " + method + "\n pub fn good(self) -> i32\n}\n"
                     "fn f(_x: dyn @Bad) {}" + MAIN), "E0617"
    yield "receiver conflict", """trait @M { pub fn upd(self#, val: dyn @M) -> i32 }
fn go(r#: dyn @M) -> i32 { return r#.upd(r) }
""" + MAIN, "E0475"
    yield "duplicate transfer", """trait @Sink {
    type Item
    pub fn take(self, cede value: Item, cede other: Item) -> i32
}
fn action(r: dyn @Sink<Item=i32>) -> i32 {
    auto v = 2:i32
    r.take(cede v, cede v)
    return v
}
""" + MAIN, "E0475"
    yield "generic host", """trait @R {
    type Item
    pub fn get(self) -> Item
}
shape Box<T>(value: T)
impl<T> Box<T>@R {
    type Item = T
    pub fn get(self) -> Item { return self.value }
}
fn get(r: dyn @R<Item=u8>) -> u8 { return r.get() }
fn main() -> i32 {
    auto b = Box<u8>(value = 7:u8)
    return get(b) as i32 - 7
}
""", ""
    yield "reordered bindings", """trait @Codec {
    type Input
    type Output
    pub fn convert(self, v: Input) -> Output
}
shape X()
impl X@Codec {
    type Output = i32
    type Input = u8
    pub fn convert(self, v: Input) -> Output { return v as i32 }
}
fn run(c: dyn @Codec<Output=i32,Input=u8>) -> i32 { return c.convert(7:u8) }
fn main() -> i32 {
    auto x = X()
    return run(x) - 7
}
""", ""
    yield "nested result", """import core/option::{Option}
trait @View {
    type Item
    pub fn value(self) -> Option<Item>
}
fn get(r: dyn @View<Item=u8>) -> Option<u8> { return r.value() }
""" + MAIN, ""
    yield "ordinary consuming argument", """trait @Sink {
    type Item
    pub fn take(self#, cede value: Item) -> Item
}
fn go(r#: dyn @Sink<Item=i32>, cede x: i32) -> i32 { return r#.take(cede x) }
""" + MAIN, ""
    yield "nominal mismatch", READ + """type Count = i32
fn accept(x: dyn @Read<Item=Count>) -> i32 { return x.size() }
fn bad(r: Reader) -> i32 { return accept(r) }
""" + MAIN, "E04571"
    yield "hidden nested type", """pub trait @R {
    type Item
    pub fn read(self) -> Item
}
shape Hidden()
pub fn leak(_v: dyn @R<Item=[Hidden;3]>) {}
""" + MAIN, "E0406"
    prerequisite = """trait @Base {}
trait @Sub
where:
    Self: @Base
{
    type Item
    pub fn own(self) -> Item
}
shape S()
impl S@Base {}
impl S@Sub {
    type Item = i32
    pub fn own(self) -> Item { return 7 }
}
alias SubView = dyn @Sub<Item=i32>
"""
    yield "prerequisite", prerequisite + """
fn test(v: SubView) -> i32 { return v.own() }
fn main() -> i32 {
    auto s = S()
    return test(s) - 7
}
""", ""
    yield "missing prerequisite", prerequisite.replace("impl S@Base {}", "") + MAIN, "E0608"
    yield "no upcast", prerequisite + """
fn base(_x: dyn @Base) {}
fn test(v: SubView) { base(v) }
""" + MAIN, "E04571"
    yield "no inherited item", """trait @Base { type Item }
trait @Sub
where:
    Self: @Base
{
    pub fn own(self) -> Item
}
fn reject(_v: dyn @Sub) {}
""" + MAIN, "E0617"
    loans = """trait @Reader {
    type Item
    pub fn view(self) -> &Item <- self
    pub fn update(self#) -> i32
}
shape R(x: i32)
impl R@Reader {
    type Item = i32
    pub fn view(self) -> &Item <- self { return self.&x }
    pub fn update(self#) -> i32 { return self.x }
}
alias V = dyn @Reader<Item=i32>
fn borrow(r: V) -> &i32 <- r { return r.view() }
fn touch(r#: V) -> i32 { return r#.update() }
"""
    for name, body, code in (
        ("returned loan", "fn f(r: R) -> i32 { auto &b = borrow(r)\n return b }", ""),
        ("local escape", "fn f() -> &i32 { auto r = R(x=7)\n return borrow(r) }", "E0455"),
        ("extended loan", "fn f(r#: R) -> i32 { auto &b = borrow(r)\n return touch(r#) + b }", "E0475"),
        ("view loan", "fn f(r#: V) -> i32 { auto &b = r.view()\n return r#.update() + b }", "E0441"),
        ("temporary loan", "fn f() { auto &b = borrow(R(x=7)) }", "E0456"),
    ):
        yield name, loans + body + MAIN, code
    for name, origin, returned, code in (("loan", " <- self", " <- r", ""),
                                         ("missing source", "", " <- r", "E0406"),
                                         ("escape", " <- self", "", "E0454")):
        yield name, ("trait @M { type Item\n pub fn get(self) -> &Item" + origin +
                     " }\nfn go(r: dyn @M<Item=i32>) -> &i32" + returned +
                     " { return r.get() }" + MAIN), code


def ordinary_calls():
    common = """trait @R {
    pub fn get(self) -> i32
}
shape X(val: i32)
impl X@R {
    pub fn get(self) -> i32 { return self.val }
}
"""
    main = """fn main() -> i32 {
    auto x = X(val = 37)
    return run(x) - 37
}
"""
    direct = "fn run(x: dyn @R) -> i32 { return x.get() }\n"
    yield "free", common + direct + main
    yield "free alias", common + "alias V = dyn @R\nfn run(x: V) -> i32 { return x.get() }\n" + main
    client = """shape Client()
impl Client {
    pub fn run(self, x: dyn @R) -> i32 { return x.get() }
}
"""
    alias = "alias V = dyn @R\n" + client.replace("dyn @R", "V")
    concrete = main.replace("return run(x)", "auto h = Client()\n    return h.run(x)")
    yield "member", common + client + concrete
    yield "member alias", common + alias + concrete
    forward = """fn run(v: dyn @R) -> i32 {
    auto h = Client()
    return h.run(v)
}
"""
    yield "member forward", common + client + forward + main
    yield "member alias forward", common + alias + forward + main
    yield "free forward", common + direct + """fn outer(v: dyn @R) -> i32 {
    return run(v)
}
""" + main.replace("run(x)", "outer(x)")
    caller = """trait @Caller {
    pub fn run(self, x: dyn @R) -> i32
}
"""
    dictionary = common + caller + client.replace("impl Client {", "impl Client@Caller {")
    for name, formal in (("dictionary", "X"), ("dictionary forward", "dyn @R")):
        yield name, dictionary + "fn outer(h: dyn @Caller, v: " + formal + """) -> i32 {
    return h.run(v)
}
fn main() -> i32 {
    auto c = Client()
    auto x = X(val = 37)
    return outer(c, x) - 37
}
"""


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path, required=True)
    parser.add_argument("--all-modes", action="store_true")
    parser.add_argument("--output-receipt", type=Path)
    args = parser.parse_args()
    tokac = args.build_dir.resolve() / "bin" / ("tokac.exe" if os.name == "nt" else "tokac")
    env = {k: v for k, v in os.environ.items() if not k.startswith("TOKA_")}
    env.update(TOKA_LIB=str(ROOT / "lib"), TOKA_USE_LIB_CACHE="0")
    results = []

    def check(cwd, name, source, expected, *, ordinary=False):
        path = cwd / "main.tk"
        path.write_text(source, encoding="utf-8")
        modes = [("--check-only",)]
        if ordinary:
            modes.extend([("-c", "--emit-interface", "-o", "test.o"),
                          ("--emit-llvm", "--emit-interface", "-o", "test.ll")])
        elif args.all_modes or name == "real call":
            modes.extend([("-c", "-o", "test.o"), ("--emit-llvm", "-o", "test.ll")])
        for flags in modes:
            cmd = [str(tokac), "--diagnostics-json", *flags, "-I", ".", "-I", str(ROOT), path.name]
            for file in ("test.o", "test.ll", "test.tki"):
                (cwd / file).unlink(missing_ok=True)
            existing = set(cwd.iterdir())
            run = subprocess.run(cmd, cwd=cwd, env=env, text=True,
                                 capture_output=True, timeout=90)
            code = expected
            emit = flags[0] != "--check-only" and not expected.startswith("E")
            diagnostics = json.loads(run.stdout)["diagnostics"]
            errors = [d["code"] for d in diagnostics if d["severity"] == "error"]
            codes = [d["code"] for d in diagnostics]
            expected_errors = [code] if code.startswith("E") else []
            if name == "expression receiver rollback":
                # Binding the rejected result also fails. The original source
                # and the untransferred argument must remain available.
                expected_errors.append("E0402")
                for diag, token in zip((d for d in diagnostics if d["severity"] == "error"),
                                       ("amount", "rejected")):
                    pos = diag["primary"]["range"]["start"]
                    if not source.splitlines()[pos["line"]][pos["character"]:].startswith(token):
                        raise RuntimeError(f"wrong rollback site: {diag}")
            if (run.returncode != int(code.startswith("E")) or
                    errors != expected_errors or
                    (code and code not in codes) or
                    (emit and not (cwd / flags[-1]).is_file()) or
                    (not emit and any(f.suffix in (".o", ".ll", ".tki")
                                      for f in set(cwd.iterdir()) - existing))):
                raise RuntimeError(f"{name} {flags}: {run.returncode} {diagnostics} {run.stderr}")
            if name in BINDINGS and code:
                primary = next(d for d in diagnostics if d["severity"] == "error")
                position = primary["primary"]["range"]["start"]
                line = source.splitlines()[position["line"]]
                if not line[position["character"]:].startswith(BINDINGS[name][2]):
                    raise RuntimeError(f"{name} points at the wrong token: {primary}")
            if any(d["code"] == "E0463" and "Item=" in d["message"] for d in diagnostics):
                raise RuntimeError(f"{name}: binding parsed as an undeclared type")
            results.append(dict(name=name, flags=flags, expected=code, exit=run.returncode,
                                input_sha256=hashlib.sha256(source.encode()).hexdigest(),
                                output_sha256=hashlib.sha256((cwd / flags[-1]).read_bytes()).hexdigest()
                                if emit else None, diagnostics=diagnostics))

        if ordinary:
            exe = cwd / ("run.exe" if os.name == "nt" else "run")
            for opt in ("-O0", "-O2"):
                subprocess.run([str(tokac), opt, path.name, "-o", str(exe)], cwd=cwd,
                               env=env, check=True, timeout=90)
                subprocess.run([str(exe)], cwd=cwd, env=env, check=True, timeout=30)

    for name, source in ordinary_calls():
        with tempfile.TemporaryDirectory() as work:
            check(Path(work), name, source, "", ordinary=True)
    for name, source, expected in cases():
        with tempfile.TemporaryDirectory() as work:
            check(Path(work), name, source, expected)
    for mode in ("source", "interface"):
        with tempfile.TemporaryDirectory() as work:
            cwd = Path(work)
            if mode == "source":
                (cwd / "provider.tk").write_text(PROVIDER, encoding="utf-8")
            else:
                with tempfile.TemporaryDirectory() as build:
                    root = Path(build)
                    (root / "provider.tk").write_text(PROVIDER, encoding="utf-8")
                    subprocess.run([str(tokac), "-c", "--emit-interface", "provider.tk",
                                    "-o", "provider.o"], cwd=root, env=env, check=True, timeout=90)
                    for file in ("provider.o", "provider.tki"):
                        shutil.copyfile(root / file, cwd / file)
            for method, code in (("read", ""), ("secret", "E0437")):
                check(cwd, mode + "-" + method, """import provider::{Box, @Reader as Local}
fn use(x: dyn @Local<Item=i32>) -> i32 { return x.""" + method + """() }
fn main() -> i32 {
    auto x = Box(n = 7)
    return use(x) - 7
}
""", code)
            check(cwd, mode + "-projection", """import provider::{Box, @Reader as Local}
fn use(x: dyn @Local<Item=Box@Local::Item>) -> i32 { return x.read() }
fn main() -> i32 {
    auto x = Box(n = 7)
    return use(x) - 7
}
""", "")
            check(cwd, mode + "-wrong-owner", """import provider::{Box as Imported, @Reader as Local}
shape Box(n: i32)
fn use(_x: dyn @Local<Item=Box@Local::Item>) {}
""" + MAIN, "E0615")
    if args.output_receipt:
        args.output_receipt.write_text(json.dumps(results, indent=2) + "\n", encoding="utf-8")
    print(f"dyn trait semantics: {len(results)} checks passed")


if __name__ == "__main__":
    main()
