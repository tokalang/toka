#include "toka/Parser.h"
#include "toka/Sema.h"
#include "toka/SourceManager.h"
#include <iostream>

bool g_JsonDiagnostics = false;

#define CHECK(condition)                                                       \
  do {                                                                         \
    if (!(condition)) {                                                        \
      std::cerr << __LINE__ << ": " #condition "\n";                           \
      return 1;                                                                \
    }                                                                          \
  } while (false)

int main() {
  using namespace toka;
  SourceManager sources;
  DiagnosticEngine::init(sources);
  DiagnosticEngine::reset();
  DiagnosticEngine::setPrintingEnabled(false);
  auto parse = [&](const std::string &file, const std::string &crate,
                   const std::string &path, const std::string &text) {
    auto tokens = Lexer(text.c_str(), sources.addFile(file, text)).tokenize();
    auto module = Parser(tokens, file).parseModule();
    module->SourcePath = module->ResolvedPath = file;
    module->ShadowCoordinateKnown = true;
    module->ShadowCrateId = crate;
    module->ShadowLogicalModulePath = path;
    return module;
  };

  const std::string provider = R"(
pub type Mark = u8
pub shape Token(pub value: u8)
pub trait @Codec {
    type Input
    type Output
    pub fn convert(self, value: Input) -> Output
}
)";
  auto a = parse("a.tk", "alpha", "model", provider);
  auto b = parse("b.tk", "beta", "model", provider);
  auto c = parse("c.tk", "alpha", "other", provider);
  auto consumer = parse("use.tk", "client", "use", R"(
import a::{@Codec as First, @Codec as Again, Mark as MarkA, Token as TokenA, Token as AlsoToken}
import b::{@Codec as Second, Mark as MarkB, Token as TokenB}
import c::{@Codec as Third}
trait @Source {
    type Value
    pub fn get(self) -> Value
}
shape Holder<T>(value: T)
impl<T> Holder<T>@Source {
    type Value = T
    pub fn get(self) -> Value { return self.value }
}
alias T = u16
alias Outer = T
alias Byte = u8
alias Octet = Byte
type Id = u8
alias A = dyn @First<Output = [Octet;4], Input = u8>
alias B = dyn @Again<Input = Byte, Output = [u8;4]>
alias C = dyn @Second<Input = u8, Output = [u8;4]>
alias D = dyn @Third<Input = u8, Output = [u8;4]>
alias E = dyn @First<Input = Id, Output = [u8;4]>
alias F<T> = dyn @First<Output = [T;4], Input = T>
alias G = dyn @First<Input = MarkA, Output = [u8;4]>
alias H = dyn @First<Input = MarkB, Output = [u8;4]>
alias I = dyn @First<Input = [TokenA;2], Output = [u8;4]>
alias J = dyn @First<Input = [TokenB;2], Output = [u8;4]>
alias K<T> = dyn @First<Input = T, Output = [Outer;4]>
alias L = dyn @First<Input = T, Output = [T;4]>
alias R<T> = dyn @First<Input = (part: T, ok: bool), Output = [T;4]>
alias S = dyn @First<Input = (part: u8, ok: bool), Output = [u8;4]>
alias Tuple<T> = dyn @First<Input = (T,bool), Output = [T;4]>
alias Concrete = dyn @First<Input = (u8,bool), Output = [u8;4]>
alias Left = dyn @First<Input = (part: TokenA, ok: bool), Output = (TokenA,u8)>
alias Same = dyn @First<Input = (part: AlsoToken, ok: bool), Output = (AlsoToken,u8)>
alias Right = dyn @First<Input = (part: TokenB, ok: bool), Output = (TokenB,u8)>
alias Nested<T> = dyn @First<Input = (part: [T;2], ok: bool), Output = (T,u8)>
alias Actual = dyn @First<Input = (part: [AlsoToken;2], ok: bool), Output = (AlsoToken,u8)>
alias Project<T> = dyn @First<Input = Holder<T>@Source::Value, Output = [T;4]>
alias Specific = dyn @First<Input = Holder<u8>@Source::Value, Output = [u8;4]>
alias ProjectA = dyn @First<Input = Holder<TokenA>@First::Input, Output = u8>
alias ProjectAgain = dyn @First<Input = Holder<AlsoToken>@Again::Input, Output = u8>
alias DifferentSubject = dyn @First<Input = Holder<TokenB>@First::Input, Output = u8>
alias DifferentTrait = dyn @First<Input = Holder<TokenA>@Second::Input, Output = u8>
alias DifferentMember = dyn @First<Input = Holder<TokenA>@First::Output, Output = u8>
alias NestedProjection<T> = dyn @First<Input = fn(T)->(part: Holder<T>@Source::Value,ok: bool), Output = [T;4]>
alias NestedSpecific = dyn @First<Input = fn(u8)->(part: Holder<u8>@Source::Value,ok: bool), Output = [u8;4]>
)");
  CHECK(!DiagnosticEngine::hasErrors());
  for (auto &import : consumer->Imports)
    if (!import->IsImplicit)
      import->ResolvedPath = import->PhysicalPath + ".tk";

  // Resolve types without granting permission to execute a bound call.
  Sema sema;
  for (auto *module : {a.get(), b.get(), c.get(), consumer.get()})
    sema.declareGlobals(*module);
  CHECK(!DiagnosticEngine::hasErrors());
  CHECK(consumer->DynTraitApplications.size() == 30);
  auto schema = [&](size_t index) {
    auto syntax = consumer->DynTraitApplications.at(index);
    return std::dynamic_pointer_cast<DynTraitType>(
        sema.resolveType(Type::fromSyntax(syntax)));
  };
  auto first = schema(0);
  auto again = schema(1);
  CHECK(first && again && first->Trait.Declaration == a->Traits[0].get());
  CHECK(first->Trait.Bindings[0].Name == "Input");
  CHECK(first->Trait.Bindings[1].Name == "Output");
  CHECK(first->Trait.Bindings[1].NameBegin ==
        consumer->DynTraitApplications[0]->Trait->Bindings[0].NameBegin);
  CHECK(first->equals(*again));
  CHECK(first->canonicalIdentity() == again->canonicalIdentity());
  CHECK(first->getMangledName() == again->getMangledName());
  CHECK(first->equals(*Type::fromSyntax(first->toSyntax())));
  CHECK(first->valueOwnership() == ValueOwnership::BorrowedView);
  for (auto other : {schema(2), schema(3), schema(4)}) {
    CHECK(other && other->Trait.Declaration);
    CHECK(!first->equals(*other));
    CHECK(!first->isCompatibleWith(*other));
    CHECK(first->getMangledName() != other->getMangledName());
  }

  auto writable = std::dynamic_pointer_cast<DynTraitType>(
      first->withAttributes(true, false));
  CHECK(writable && writable->schemaIdentity() == first->schemaIdentity());
  CHECK(!writable->equals(*first));
  auto mark = std::dynamic_pointer_cast<ShapeType>(schema(6)->Trait.Bindings[0].Value);
  CHECK(mark && mark->NominalAlias == a->TypeAliases[0].get());
  CHECK(!schema(6)->equals(*schema(7)));
  CHECK(!schema(8)->equals(*schema(9)));
  for (auto index : {6, 7, 8, 9}) {
    auto type = schema(index);
    CHECK(type && type->Trait.Declaration);
    CHECK(type->equals(*Type::fromSyntax(type->toSyntax())));
  }
  CHECK(first->toString() == "dyn @First<Input=u8,Output=[u8;4]>");
  CHECK(Type::fromSyntax(Parser::parseCanonicalType(first->toString()))->toString()
        == first->toString());

  auto generic = schema(5);
  CHECK(generic && generic->Trait.Declaration);
  auto specialize = [&](const std::string &type) {
    return generic->substitute({{"T", Type::fromSyntax(Parser::parseCanonicalType(type))}});
  };
  CHECK(generic->toString() == "dyn @First<Input=T,Output=[T;4]>");
  auto reified = sema.resolveType(Type::fromSyntax(generic->toSyntax()));
  CHECK(reified->equals(*generic));
  CHECK(first->equals(*specialize("u8")));
  const auto byte = std::make_shared<PrimitiveType>("u8");
  CHECK(first->equals(*reified->substitute({{"T", byte}})));
  // Outer sees the module alias T, while K's use of T is a parameter.
  CHECK(schema(10)->substitute({{"T", byte}})->toString() ==
        "dyn @First<Input=u8,Output=[u16;4]>");
  CHECK(schema(11)->equals(*specialize("u16")));
  CHECK(!first->equals(*specialize("u16")));

  // Anonymous records and tuples have structural children even when carried
  // by a ShapeType. A printed import alias cannot stand in for its owner.
  for (auto index : {12, 14, 21, 28}) {
    auto substituted = schema(index)->substitute({{"T", byte}});
    auto concrete = schema(index + 1);
    CHECK(substituted->equals(*concrete));
    CHECK(substituted->toString() == concrete->toString());
    CHECK(substituted->canonicalIdentity() == concrete->canonicalIdentity());
    CHECK(substituted->equals(*Type::fromSyntax(substituted->toSyntax())));
  }
  auto projected = std::dynamic_pointer_cast<ShapeType>(
      schema(21)->Trait.Bindings[0].Value);
  CHECK(projected && projected->SourceSyntax &&
        projected->SourceSyntax->ProjectionDeclaration == consumer->Traits[0].get());
  auto projection = schema(23);
  CHECK(projection->equals(*schema(24)));
  CHECK(projection->getMangledName() == schema(24)->getMangledName());
  for (auto index : {25, 26, 27}) {
    CHECK(!projection->equals(*schema(index)));
    CHECK(projection->schemaIdentity() != schema(index)->schemaIdentity());
  }
  CHECK(projection->equals(*Type::fromSyntax(projection->toSyntax())));
  CHECK(projection->equals(*sema.resolveType(Type::fromSyntax(projection->toSyntax()))));

  auto left = schema(16), same = schema(17), right = schema(18);
  CHECK(left->equals(*same));
  CHECK(left->schemaIdentity() == same->schemaIdentity());
  CHECK(left->getMangledName() == same->getMangledName());
  CHECK(!left->equals(*right));
  for (size_t i = 0; i < 2; ++i) {
    auto value = left->Trait.Bindings[i].Value;
    CHECK(value->canonicalIdentity() == same->Trait.Bindings[i].Value->canonicalIdentity());
    CHECK(value->canonicalIdentity() != right->Trait.Bindings[i].Value->canonicalIdentity());
    CHECK(value->equals(*Type::fromSyntax(value->toSyntax())));
  }
  auto token = std::make_shared<ShapeType>("TokenA");
  token->resolve(a->Shapes[0].get());
  auto nested = schema(19)->substitute({{"T", token}});
  CHECK(nested->equals(*schema(20)));
  CHECK(nested->equals(*sema.resolveType(Type::fromSyntax(nested->toSyntax()))));
  for (const auto &[left, right] : std::vector<std::pair<std::string, std::string>>{
           {"*Node", "?Node"}, {"*?Node", "**Node"}, {"&Node", "&Node#"},
           {"Pair<u8,u16>", "Pair<u16,u8>"}, {"fn(u8)->u8", "fn(u8)->u16"}}) {
    auto l = specialize(left);
    auto r = specialize(right);
    CHECK(!l->equals(*r));
    CHECK(l->equals(*Type::fromSyntax(l->toSyntax())));
    CHECK(l->canonicalIdentity() != r->canonicalIdentity());
  }
  CHECK(Type::fromSyntax(Parser::parseCanonicalType("dyn fn(i32)->i32"))->isDynFn());
  CHECK(!DiagnosticEngine::hasErrors());
  // Check a real call, the selected slot and the substituted signature.
  // Lowering remains gated separately until the ABI is available.
  DiagnosticEngine::reset();
  auto calls = parse("calls.tk", "client", "calls", R"(
trait @Read {
    type Item
    pub fn size(self) -> i32
    pub fn read(self#, value: Item) -> Item
}
alias View = dyn @Read<Item = u8>
fn consume(r#: View) -> u8 { return r#.read(7:u8) }
fn relay(r#: View) -> u8 { return consume(r#) }
)");
  CHECK(!DiagnosticEngine::hasErrors());
  calls->Imports.clear();
  Sema dispatch;
  dispatch.declareGlobals(*calls);
  CHECK(dispatch.checkModule(*calls));
  auto returned = [&](size_t index) {
    auto *stmt = dynamic_cast<ReturnStmt *>(
        calls->Functions[index]->Body->Statements.front().get());
    return stmt ? stmt->ReturnValue.get() : nullptr;
  };
  auto *method = dynamic_cast<MethodCallExpr *>(returned(0));
  CHECK(method && method->DynDispatch);
  const auto &plan = *method->DynDispatch;
  CHECK(plan.Declaration == calls->Traits[0]->Methods[1].get());
  CHECK(plan.Slot == 1 && plan.Writable && plan.Receiver.RootName == "r");
  CHECK(plan.Signature->Args[1].ResolvedType->toString() == "u8");
  CHECK(plan.Signature->ResolvedReturnType->toString() == "u8");
  CHECK(plan.Consumed.size() == 1 && !plan.Consumed[0]);
  auto *call = dynamic_cast<CallExpr *>(returned(1));
  CHECK(call && call->DynArguments.count(0));
  const auto &forward = call->DynArguments.at(0);
  CHECK(forward.Forwarded && forward.Writable && !forward.Implementation);
  CHECK(forward.Path.RootName == "r" && forward.Path.RootID);
  CHECK(!dispatch.validateDynLoweringAvailability());
  CHECK(DiagnosticEngine::records().back().Code == "E0617");
  const std::string read = R"(
trait @Read {
    type Item
    pub fn read(self) -> Item
}
alias View = dyn @Read<)";
  int number = 0;
  for (const auto &[input, expected] : std::vector<std::pair<std::string, std::string>>{
           {"&i32#", "named associated"},
           {"Item = _", "explicit associated"}, {"Missing = u8", "unknown associated"},
           {"Item = u8, Item = u8", "duplicate binding"},
           {"Item = [Absent;4]", "Type 'Absent' is undefined"}}) {
    DiagnosticEngine::reset();
    auto module = parse("negative" + std::to_string(++number) + ".tk",
                        "client", "negative", read + input + ">\n");
    CHECK(!DiagnosticEngine::hasErrors());
    module->Imports.clear(); // No implicit prelude in this in-memory fixture.
    Sema checker;
    checker.declareGlobals(*module);
    CHECK(!checker.checkModule(*module));
    bool found = false;
    for (const auto &record : DiagnosticEngine::records()) {
      if (record.Level != DiagLevel::Error)
        continue;
      CHECK(record.Code == "E0617" ||
            (record.Code == "E0463" && record.Message == "Type 'Absent' is undefined"));
      if (record.Message.find(expected) != std::string::npos) {
        CHECK(record.Line == 6);
        if (record.Code == "E0463")
          CHECK(record.Length == 6);
        if (expected == "duplicate binding")
          CHECK(!record.Related.empty() && record.Related[0].Column < record.Column);
        found = true;
      }
    }
    CHECK(found);
  }
  // Check the use site's scope, including dormant bodies and nested methods.
  DiagnosticEngine::reset();
  auto scopes = parse("scopes.tk", "client", "scopes", R"(trait @Read {
    type Item
    pub fn read(self) -> Item
}
fn unrelated<Missing>(unused: Missing) {}
fn check(r: dyn @Read<Item = Missing>) {}
fn dormant<Local>() { auto x = 1 as dyn @Read<Item = [Local;2]> }
shape Host<X>(value: X)
impl<X> Host<X> {
    fn check<Y>(self, r: dyn @Read<Item = fn(X,Y)->[Y;2]>) {}
    fn other(self, r: dyn @Read<Item = Y>) {}
}
trait @Other {
    fn apply<Z>(self, r: dyn @Read<Item = Z>)
}
alias Generic<A> = dyn @Read<Item = A>
alias Outside = dyn @Read<Item = A>
)");
  CHECK(!DiagnosticEngine::hasErrors());
  scopes->Imports.clear();
  Sema lexical;
  lexical.declareGlobals(*scopes);
  CHECK(!lexical.checkModule(*scopes));
  int illegalCarriers = 0;
  std::vector<int> undefined;
  for (const auto &record : DiagnosticEngine::records()) {
    if (record.Level != DiagLevel::Error)
      continue;
    if (record.Code == "E0406" && record.Line == 7)
      ++illegalCarriers;
    else {
      CHECK(record.Code == "E0463");
      undefined.push_back(record.Line);
    }
  }
  CHECK(illegalCarriers == 1);
  CHECK(undefined == std::vector<int>({6, 11, 17}));
  return 0;
}
