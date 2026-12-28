// Copyright (c) 2025 YiZhonghua<zhyi@dpai.com>. All rights reserved.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.
#include "toka/Sema.h"
#include "toka/SemanticEvidence.h"
#include "toka/SourceManager.h"
#include <algorithm>
#include <llvm/ADT/ScopeExit.h>
#include <cctype>

namespace toka {

namespace {

template <typename Predicate>
bool anyTypeNode(const TypeSyntaxPtr &node, const Predicate &matches) {
  if (!node)
    return false;
  if (matches(*node) || anyTypeNode(node->Subject, matches) ||
      anyTypeNode(node->Result, matches))
    return true;
  for (const auto &arg : node->Arguments)
    if (anyTypeNode(arg.Type, matches))
      return true;
  for (const auto &elem : node->Elements)
    if (anyTypeNode(elem, matches))
      return true;
  for (const auto &field : node->Fields)
    if (anyTypeNode(field.Type, matches))
      return true;
  if (node->Trait)
    for (const auto &item : node->Trait->Bindings)
      if (anyTypeNode(item.Value, matches))
        return true;
  return false;
}

const TypeSyntax *boundView(const TypeSyntaxPtr &syntax) {
  const TypeSyntax *view = nullptr;
  anyTypeNode(syntax, [&](const TypeSyntax &node) {
    if (!node.Trait || node.Trait->Bindings.empty())
      return false;
    view = &node;
    return true;
  });
  return view;
}

void recordRejectedCarrier(const TypeSyntax &node, SourceLocation loc, size_t start,
                           const TraitDecl *declaration = nullptr) {
  if (!SemanticEvidence::dynEnabled())
    return;
  auto view = std::static_pointer_cast<DynTraitType>(
      Type::fromSyntax(std::make_shared<TypeSyntax>(node)));
  if (declaration)
    view->Trait.Declaration = declaration;
  SemanticEvidence::recordDyn(*view, loc, start);
}

} // namespace

bool Sema::validateDynTraitObjectSafety(const DynTraitType &view,
                                        SourceLocation loc) {
  const auto &ref = view.Trait;
  const auto *trait = ref.Declaration ? ref.Declaration
                                      : findVisibleTraitDecl(ref.Name, loc);
  if (!trait)
    return true; // Visibility lookup reports unknown names.
  auto fail = [&](const std::string &reason) {
    DiagnosticEngine::report(loc.isValid() ? loc : trait->Loc,
                             DiagID::ERR_DYN_TRAIT_NOT_OBJECT_SAFE,
                             trait->Name, ref.Name, reason);
    HasError = true;
    return false;
  };
  if (m_NonDispatchableProtocols.count(trait))
    return fail("compiler protocols do not provide a borrowed method dictionary");
  if (!trait->GenericParams.empty())
    return fail("generic traits are not object-safe");
  std::set<std::string> inherited;
  for (const auto &bound : trait->SelfTraitBounds)
    if (auto *base = findVisibleTraitDecl(bound, trait->Loc))
      for (const auto &item : base->AssociatedTypes)
        inherited.insert(item.Name);
  for (const auto &item : trait->AssociatedTypes) {
    if (item.IsPer)
      return fail("per type is not supported on dyn traits");
    if (ref.Bindings.empty())
      return fail("missing binding for '" + item.Name + "'");
    inherited.erase(item.Name);
  }

  auto unsafeType = [&](const TypeSyntaxPtr &syntax) {
    return anyTypeNode(syntax, [&](const TypeSyntax &node) {
      // An explicit projection on a concrete owner does not inherit a
      // prerequisite item merely because its member has the same spelling.
      return node.NodeKind == TypeSyntax::Kind::Named &&
             (node.Text == "Self" || inherited.count(node.Text));
    });
  };
  for (const auto &method : trait->Methods) {
    const std::string label = "method '" + method->Name + "' ";
    if (method->Effect != EffectKind::None)
      return fail("async trait methods are not object-safe; dynamic dispatch is not supported");
    if (!method->GenericParams.empty())
      return fail(label + "is generic");
    if (method->Args.empty() || method->Args.front().Name != "self")
      return fail(label + "has no receiver");
    const auto &self = method->Args.front();
    if (self.IsCeded)
      return fail(label + "consumes its receiver with 'cede self'");
    if (self.IsInit || self.IsValueBlocked || !self.TypeSyntax ||
        self.TypeSyntax->NodeKind != TypeSyntax::Kind::Named ||
        self.TypeSyntax->Text != "Self")
      return fail(label + "requires a receiver other than self or self#");
    if (unsafeType(method->ReturnTypeSyntax))
      return fail(label + "uses Self or a prerequisite associated type in its result");
    for (size_t i = 1; i < method->Args.size(); ++i)
      if (unsafeType(method->Args[i].TypeSyntax))
        return fail(label + "uses Self or a prerequisite associated type in a parameter");
  }
  return true;
}

bool Sema::validateDynTraitObjectSafetyInType(const std::string &typeName,
                                              SourceLocation loc) {
  return validateDynTraitObjectSafetyInType(toka::Type::fromString(typeName),
                                            loc);
}

bool Sema::validateDynTraitObjectSafetyInType(std::shared_ptr<toka::Type> type,
                                              SourceLocation loc) {
  if (!type)
    return true;

  bool ok = true;
  if (auto *dyn = dynamic_cast<DynTraitType *>(type.get())) {
    // Source applications are checked with their declaration scope intact.
    if (!dyn->Trait.Bindings.empty() || dyn->Trait.NameLoc.isValid())
      return true;
    return validateDynTraitObjectSafety(*dyn, loc);
  }

  if (type->isPointer()) {
    ok = validateDynTraitObjectSafetyInType(type->getPointeeType(), loc) && ok;
  }

  if (auto element = type->getArrayElementType())
    ok = validateDynTraitObjectSafetyInType(element, loc) && ok;
  if (auto *wrapper = dynamic_cast<UninitType *>(type.get()))
    ok = validateDynTraitObjectSafetyInType(wrapper->InnerType, loc) && ok;
  if (auto *outcome = dynamic_cast<MissOutcomeType *>(type.get()))
    ok = validateDynTraitObjectSafetyInType(outcome->PayloadType, loc) && ok;

  if (auto fn = std::dynamic_pointer_cast<toka::FunctionType>(type)) {
    for (const auto &param : fn->ParamTypes) {
      ok = validateDynTraitObjectSafetyInType(param, loc) && ok;
    }
    ok = validateDynTraitObjectSafetyInType(fn->ReturnType, loc) && ok;
  }

  if (auto dynFn = std::dynamic_pointer_cast<toka::DynFnType>(type)) {
    for (const auto &param : dynFn->ParamTypes) {
      ok = validateDynTraitObjectSafetyInType(param, loc) && ok;
    }
    ok = validateDynTraitObjectSafetyInType(dynFn->ReturnType, loc) && ok;
  }

  if (auto shape = std::dynamic_pointer_cast<toka::ShapeType>(type)) {
    if (shape->SourceSyntax) {
      for (const auto &field : shape->SourceSyntax->Fields)
        ok = validateDynTraitObjectSafetyInType(Type::fromSyntax(field.Type), loc) && ok;
      for (const auto &element : shape->SourceSyntax->Elements)
        ok = validateDynTraitObjectSafetyInType(Type::fromSyntax(element), loc) && ok;
    }
    for (const auto &arg : shape->GenericArgs) {
      ok = validateDynTraitObjectSafetyInType(arg, loc) && ok;
    }
  }

  return ok;
}

void Sema::deferDynLowering(const DynTraitType &view, SourceLocation loc) {
  if (!m_DeferredDyn)
    m_DeferredDyn.emplace(loc, view.Trait.Name);
}

bool Sema::validateDynLoweringAvailability() {
  if (!m_DeferredDyn)
    return true;
  const auto &[loc, name] = *m_DeferredDyn;
  DiagnosticEngine::report(loc, DiagID::ERR_DYN_TRAIT_NOT_OBJECT_SAFE, name, name,
                           "this borrowed dispatch ABI is not yet available for code generation");
  HasError = true;
  return false;
}

bool Sema::validDynCarrier(const std::shared_ptr<Type> &type, SourceLocation loc) {
  if (!m_HasBoundDyn || !type)
    return true;
  const auto syntax = type->toSyntax();
  const auto *view = boundView(syntax);
  if (!view)
    return true;
  const auto start = DiagnosticEngine::records().size();
  DiagnosticEngine::report(loc, DiagID::ERR_GENERIC_SEMA,
      "a bound dyn view cannot be stored, returned, captured or wrapped");
  if (!m_D3SpeculativeCallDepth && !m_IsPrecomputingCaptures)
    recordRejectedCarrier(*view, loc, start);
  HasError = true;
  return false;
}

bool Sema::checkDynTraitApplications(Module &M) {
  m_HasBoundDyn |= !M.DynTraitApplications.empty();
  bool valid = true;
  // Some uses (including uninstantiated bodies) never reach checkExpr.
  // Check ordinary facets here too, before later passes can skip them.
  for (const auto &use : M.WrittenTypeUses) {
    anyTypeNode(use.Syntax, [&](const TypeSyntax &node) {
      if (node.Trait && node.Trait->Bindings.empty()) {
        const auto &ref = *node.Trait;
        auto *trait = findVisibleTraitDecl(ref.Name, ref.NameLoc);
        DynTraitType view({ref.Name, ref.NameLoc, {}, trait, {}});
        const auto start = DiagnosticEngine::records().size();
        if (!trait) {
          DiagnosticEngine::report(ref.NameLoc, DiagID::ERR_UNDEFINED_TYPE, ref.Name);
          HasError = true;
          valid = false;
        } else {
          M.DynTraitReferences[&ref] = trait;
          const auto loc = use.DiagnosticLoc.isValid() ? use.DiagnosticLoc : ref.NameLoc;
          if (!validateDynTraitObjectSafety(view, loc))
            valid = false;
        }
        SemanticEvidence::recordDyn(view, ref.NameLoc, start);
      }
      return false;
    });
  }
  if (!m_HasBoundDyn)
    return valid;
  // A well-formed schema can still be illegal at this particular use.
  // Delay Allow until the carrier has been checked, including through aliases.
  std::map<SourceLocation, std::shared_ptr<DynTraitType>> pending;
  for (const auto &syntax : M.DynTraitApplications) {
    auto type = std::static_pointer_cast<DynTraitType>(Type::fromSyntax(syntax));
    const auto start = DiagnosticEngine::records().size();
    auto resolved = resolveDynTraitType(type, true);
    if (resolved)
      M.DynTraitReferences[syntax->Trait.get()] = resolved->Trait.Declaration;
    auto formation = llvm::make_scope_exit([&] {
      if (!SemanticEvidence::dynEnabled())
        return;
      const auto &records = DiagnosticEngine::records();
      if (resolved && std::none_of(records.begin() + start, records.end(),
              [](const auto &d) { return d.Level == DiagLevel::Error; }))
        pending.emplace(syntax->Trait->NameLoc, resolved);
      else
        SemanticEvidence::recordDyn(resolved ? *resolved : *type, syntax->Trait->NameLoc, start);
    });
    if (!resolved || !validateDynTraitObjectSafety(*resolved, syntax->Trait->NameLoc)) {
      valid = false;
      continue;
    }
    for (const auto &item : syntax->Trait->Bindings) {
      anyTypeNode(item.Value, [&](const TypeSyntax &node) {
        if (node.NodeKind == TypeSyntax::Kind::Named && node.Text != "Self" &&
            !syntax->Trait->TypeParameters.count(node.Text) &&
            Type::fromSyntax(TypeSyntax::named(node.Text, node.Begin, node.End))->isShape() &&
            !isTypeNameVisible(node.Text, node.Begin)) {
          DiagnosticEngine::report(node.Begin, static_cast<int>(node.Text.size()),
                                   DiagID::ERR_UNDEFINED_TYPE, node.Text);
          valid = false;
        }
        return false;
      });
    }
  }

  // Classify written roots before generic specialization erases their use
  // sites. An alias can name the complete view, never a container of views.
  std::set<SourceLocation> allowed;
  auto allowParams = [&](const FunctionDecl &fn) {
    if (fn.Effect != EffectKind::None)
      return;
    for (const auto &arg : fn.Args)
      if (arg.TypeSyntax && arg.Name != "self" && !arg.IsCeded &&
          !arg.IsInit && !arg.IsMorphicExempt && !arg.DefaultValue &&
          arg.Permission.HandleLayers.empty())
        allowed.insert(arg.TypeSyntax->Begin);
  };
  for (const auto &alias : M.TypeAliases)
    if (!alias->IsStrong && alias->TargetTypeSyntax)
      allowed.insert(alias->TargetTypeSyntax->Begin);
  for (const auto &fn : M.Functions)
    allowParams(*fn);
  for (const auto &impl : M.Impls)
    for (const auto &method : impl->Methods)
      allowParams(*method);
  for (const auto &trait : M.Traits)
    for (const auto &method : trait->Methods)
      allowParams(*method);

  auto isBound = [](const TypeSyntax &node) {
    return node.Trait && !node.Trait->Bindings.empty();
  };
  for (const auto &written : M.WrittenTypeUses) {
    const auto &use = written.Syntax;
    if (!anyTypeNode(use, [&](const TypeSyntax &node) {
          return isBound(node) || (node.NodeKind == TypeSyntax::Kind::Named &&
                                   TypeAliasMap.count(node.Text));
        }))
      continue;
    auto expanded = bindGenericSourceTypeSyntax(use, written.TypeParameters, &M, true);
    const auto *view = boundView(expanded);
    if (!view)
      continue;
    const auto carrierStart = DiagnosticEngine::records().size();
    auto rejectUse = [&] {
      valid = false;
      if (!SemanticEvidence::dynEnabled())
        return;
      auto known = pending.find(view->Trait->NameLoc);
      recordRejectedCarrier(*view, use->Begin, carrierStart,
          known == pending.end() ? nullptr : known->second->Trait.Declaration);
      // An expanded alias refers to a separate, valid declaration.
      if (const auto *writtenView = boundView(use))
        pending.erase(writtenView->Trait->NameLoc);
    };
    if (isBound(*expanded) && allowed.count(use->Begin)) {
      // The outer view is admitted, but expanding an item alias or an
      // enclosing generic alias can reveal a second, nested view.
      for (const auto &item : expanded->Trait->Bindings) {
        // An alias application may have supplied a concrete subject.
        if (!use->Trait && valid &&
            !normalizeDynBinding(item.Value, written.TypeParameters, true))
          rejectUse();
        if (anyTypeNode(item.Value, isBound)) {
          DiagnosticEngine::report(use->Begin, DiagID::ERR_GENERIC_SEMA,
                                   "a bound dyn view cannot be an associated item");
          rejectUse();
          break;
        }
      }
      continue;
    }
    DiagnosticEngine::report(use->Begin, DiagID::ERR_GENERIC_SEMA,
        "bound dyn is only supported as a synchronous borrowed parameter or transparent alias");
    rejectUse();
  }
  for (const auto &[loc, view] : pending)
    SemanticEvidence::recordDyn(*view, loc, DiagnosticEngine::records().size());
  if (!valid)
    HasError = true;
  return valid;
}

namespace {
std::string dynOwnerKey(const std::shared_ptr<Type> &type) {
  auto owner = type->withAttributes(false, false);
  owner->IsCede = owner->IsBlocked = false;
  return owner->canonicalIdentity();
}
} // namespace

void Sema::indexDynImpl(const TraitDecl *trait, const std::shared_ptr<Type> &owner,
                        ImplDecl *impl) {
  impl->ResolvedTrait = trait;
  if (trait && !trait->DefinitionId.empty() && owner &&
      trait->GenericParams.empty() && impl->GenericParams.empty())
    m_DynImpls[{trait->DefinitionId, dynOwnerKey(owner)}] = impl;
}

// Diagnose a missing projection before checking the specialized body. An
// unresolved formal would otherwise appear to have no methods at all.
bool Sema::validateSpecializedDynFormal(const TypeSyntaxPtr &syntax) {
  if (!m_HasBoundDyn || !syntax)
    return true;
  auto head = syntax->NodeKind == TypeSyntax::Kind::GenericApplication
                  ? syntax->Subject : syntax;
  if (!syntax->Trait && (!head || !TypeAliasMap.count(head->Text)))
    return true;
  auto formal = bindGenericSourceTypeSyntax(syntax, {}, CurrentModule, true);
  if (formal && formal->Trait) {
    const auto start = DiagnosticEngine::records().size();
    for (const auto &item : formal->Trait->Bindings)
      if (!normalizeDynBinding(item.Value, {}, true)) {
        recordRejectedCarrier(*formal, syntax->Begin, start);
        return false;
      }
  }
  return true;
}

TypeSyntaxPtr Sema::dynImplBinding(const ImplDecl &impl, const std::string &name) {
  auto item = std::find_if(impl.AssociatedTypes.begin(), impl.AssociatedTypes.end(),
      [&](const auto &assoc) { return assoc.Name == name; });
  if (item == impl.AssociatedTypes.end() || item->IsPer)
    return nullptr;
  auto syntax = item->ResolvedType ? item->ResolvedType->toSyntax(item->Loc, item->Loc)
                                   : item->TypeSyntax;
  auto *scope = getLexicalModule(item->Loc);
  return bindGenericSourceTypeSyntax(syntax, {}, scope ? scope->SourceModule : nullptr, true);
}

TypeSyntaxPtr Sema::normalizeDynBinding(TypeSyntaxPtr syntax,
                                       const std::set<std::string> &parameters,
                                       bool diagnose) {
  using Kind = TypeSyntax::Kind;
  // During declaration collection the impl index is incomplete. Keep the
  // lexical declarations intact for later specialization and checking.
  if (!CurrentModule || !CurrentScope || !anyTypeNode(syntax, [](const TypeSyntax &node) {
        return node.NodeKind == Kind::AssociatedProjection;
      }))
    return syntax;

  std::set<std::pair<const ImplDecl *, std::string>> active;
  auto reduce = [&](auto &&self, const TypeSyntaxPtr &input) -> TypeSyntaxPtr {
    auto node = std::make_shared<TypeSyntax>(*input);
    auto visit = [&](TypeSyntaxPtr &child) {
      if (!child)
        return true;
      child = self(self, child);
      return bool(child);
    };
    if (!visit(node->Subject) || !visit(node->Result))
      return nullptr;
    for (auto &arg : node->Arguments)
      if (!visit(arg.Type))
        return nullptr;
    for (auto &element : node->Elements)
      if (!visit(element))
        return nullptr;
    for (auto &field : node->Fields)
      if (!visit(field.Type))
        return nullptr;
    if (node->NodeKind != Kind::AssociatedProjection)
      return node;

    const auto *trait = node->ProjectionDeclaration;
    if (!trait) {
      if (diagnose)
        DiagnosticEngine::report(node->Begin, DiagID::ERR_UNDEFINED_TYPE, node->Text);
      return nullptr;
    }
    auto unbound = [&]() -> TypeSyntaxPtr {
      if (diagnose)
        DiagnosticEngine::report(node->Begin, DiagID::ERR_ASSOC_TYPE_PROJECTION_NOT_FOUND,
                                 node->toCanonicalString());
      return nullptr;
    };
    if (node->Arguments.size() != trait->GenericParams.size() ||
        std::none_of(trait->AssociatedTypes.begin(), trait->AssociatedTypes.end(),
                     [&](const auto &item) { return item.Name == node->MemberName; }))
      return unbound();
    // A dependent subject can only be looked up after substitution.
    if (anyTypeNode(node, [&](const TypeSyntax &part) {
          return part.NodeKind == Kind::Named && !part.NominalDeclaration &&
                 !part.NominalAlias && parameters.count(part.Text);
        }))
      return node;
    if (!node->Arguments.empty()) {
      // Static projections keep their ordinary trait-argument semantics.
      auto value = resolveAssociatedTypeProjection(node, false);
      return value ? value->toSyntax(node->Begin, node->End) : unbound();
    }
    auto owner = resolveType(Type::fromSyntax(node->Subject), false);
    if (!owner || owner->isUnknown())
      return unbound();
    auto found = m_DynImpls.find({trait->DefinitionId, dynOwnerKey(owner)});
    if (found == m_DynImpls.end())
      return unbound();
    auto key = std::make_pair(found->second, node->MemberName);
    if (!active.insert(key).second)
      return unbound();
    auto value = dynImplBinding(*found->second, node->MemberName);
    auto result = value ? self(self, value) : unbound();
    active.erase(key);
    return result;
  };
  return reduce(reduce, syntax);
}

const ImplDecl *Sema::matchDynImpl(const DynTraitType &target,
                                    const std::shared_ptr<Type> &source) {
  const auto &ref = target.Trait;
  if (!ref.Declaration || !source)
    return nullptr;
  auto owner = source;
  while (owner && owner->isPointer())
    owner = owner->getPointeeType();
  if (!owner || owner->isUnknown())
    return nullptr;
  const auto ownerKey = dynOwnerKey(owner);
  auto found = m_DynImpls.find({ref.Declaration->DefinitionId, ownerKey});
  if (found == m_DynImpls.end())
    return nullptr;
  for (const auto &bound : ref.Declaration->SelfTraitBounds) {
    auto *base = findVisibleTraitDecl(bound, ref.Declaration->Loc);
    if (!base)
      return nullptr;
    if (!m_DynImpls.count({base->DefinitionId, ownerKey}) &&
        !(base->Name == "Send" && owner->isSend(this)) &&
        !(base->Name == "Sync" && owner->isSync(this)))
      return nullptr;
  }
  const auto *impl = found->second;
  for (const auto &binding : ref.Bindings) {
    auto exact = normalizeDynBinding(dynImplBinding(*impl, binding.Name), {}, false);
    if (!exact || Type::fromSyntax(exact)->canonicalIdentity() !=
                      binding.Value->canonicalIdentity())
      return nullptr;
  }
  return impl;
}

// A failed compatibility or authority check never publishes a lowering plan.
// Keep its diagnostic local to this argument and do not infer a runtime target.
void Sema::recordRejectedDynArgument(Expr *arg, const std::shared_ptr<Type> &source,
                                     const std::shared_ptr<Type> &target,
                                     bool writable, size_t diagnosticStart) {
  if (!SemanticEvidence::dynEnabled() || m_D3SpeculativeCallDepth ||
      m_IsPrecomputingCaptures || !target || target->typeKind != Type::DynTrait)
    return;
  DynArgumentPlan rejected;
  rejected.Target = std::static_pointer_cast<DynTraitType>(target);
  rejected.Source = source;
  rejected.Forwarded = source && source->typeKind == Type::DynTrait;
  rejected.Writable = writable;
  rejected.Path = makeAccessPath(arg);
  SemanticEvidence::recordDyn(*rejected.Target, arg->Loc, diagnosticStart,
                              nullptr, &rejected);
}

bool Sema::planDynArgument(std::map<size_t, DynArgumentPlan> &plans,
                           size_t index, Expr *arg,
                           const std::shared_ptr<Type> &source,
                           const std::shared_ptr<Type> &target, bool writable) {
  auto view = std::dynamic_pointer_cast<DynTraitType>(target);
  if (!view)
    return true;
  auto actual = resolveType(source);
  auto *forwarded = dynamic_cast<DynTraitType *>(actual.get());
  const ImplDecl *impl = nullptr;
  if (forwarded) {
    if (!view->Trait.Declaration || !forwarded->Trait.Declaration ||
        view->schemaIdentity() != forwarded->schemaIdentity() ||
        (writable && !forwarded->IsWritable))
      return false;
  } else {
    impl = matchDynImpl(*view, actual);
    if (!impl)
      return false;
  }
  auto path = canonicalizeAccessPath(makeAccessPath(arg));
  if (writable && (!path || !getAccessCapability(arg, true).PayloadWritable ||
                   !getAccessCapability(arg).PayloadWritable))
    return false;
  if (writable && path.RootID) {
    SymbolInfo *info = nullptr;
    if (CurrentScope->findSymbolByID(path.RootID, info))
      info->HasBeenMutated = true;
  }
  DynArgumentPlan plan{view, actual, impl, path, forwarded != nullptr, writable, {}, {}};
  if (impl) {
    auto owner = actual;
    while (owner->isPointer())
      owner = owner->getPointeeType();
    plan.OwnerIdentity = dynOwnerKey(owner);
    for (const auto &method : view->Trait.Declaration->Methods) {
      auto target = std::find_if(impl->Methods.begin(), impl->Methods.end(),
          [&](const auto &candidate) { return candidate->Name == method->Name; });
      if (target == impl->Methods.end() || (*target)->CodegenName.empty()) {
        deferDynLowering(*view, arg->Loc);
        break;
      }
      plan.Slots.push_back({target->get(), specializeDynMethod(*view, *method)});
    }
  }
  plans[index] = std::move(plan);
  return true;
}

// The read-only return transfer planner and normal coercion must agree.
// Only use an already resolved declaration and an existing implementation.
bool Sema::hasOrdinaryDynImpl(const DynTraitType &target,
                              const std::shared_ptr<Type> &source) const {
  const auto &ref = target.Trait;
  if (!ref.Declaration || !ref.Bindings.empty())
    return false;
  auto inner = source;
  while (inner && inner->isPointer())
    inner = inner->getPointeeType();
  return inner && m_DynImpls.count({ref.Declaration->DefinitionId, dynOwnerKey(inner)});
}

// Type formation only. A complete schema does not authorize dispatch.
std::shared_ptr<DynTraitType> Sema::resolveDynTraitType(
    const std::shared_ptr<DynTraitType> &type, bool diagnose) {
  const auto &ref = type->Trait;
  const auto *decl = ref.Declaration ? ref.Declaration
                                    : findVisibleTraitDecl(ref.Name, ref.NameLoc);
  if (!decl) {
    if (diagnose)
      DiagnosticEngine::report(ref.NameLoc, DiagID::ERR_UNDEFINED_TYPE, ref.Name);
    return nullptr;
  }
  auto reject = [&](SourceLocation loc, const std::string &reason) {
    if (diagnose)
      DiagnosticEngine::report(loc, DiagID::ERR_DYN_TRAIT_NOT_OBJECT_SAFE,
                               ref.Name, ref.Name, reason);
    return nullptr;
  };
  if (m_NonDispatchableProtocols.count(decl))
    return reject(ref.NameLoc, "compiler protocols do not provide a borrowed method dictionary");
  if (!decl->GenericParams.empty())
    return reject(ref.NameLoc, "generic traits are not object-safe");

  using Binding = DynTraitType::Reference::Binding;
  std::map<std::string, const Binding *> byName;
  for (const auto &item : decl->AssociatedTypes)
    byName.emplace(item.Name, nullptr);
  for (const auto &binding : ref.Bindings) {
    if (binding.Name.empty())
      return reject(binding.TypeBegin, "expected a named associated type binding");
    auto slot = byName.find(binding.Name);
    if (slot == byName.end())
      return reject(binding.NameBegin, "unknown associated type '" + binding.Name + "'");
    if (slot->second) {
      reject(binding.NameBegin, "duplicate binding for '" + binding.Name + "'");
      if (diagnose)
        DiagnosticEngine::report(slot->second->NameBegin, DiagID::NOTE_GENERIC,
                                 "first binding is here");
      return nullptr;
    }
    if (auto *name = dynamic_cast<ShapeType *>(binding.Value.get());
        name && name->Name == "_")
      return reject(binding.TypeBegin, "expected an explicit associated type");
    slot->second = &binding;
  }

  auto result = std::make_shared<DynTraitType>(*type);
  auto &resolved = result->Trait;
  resolved.Declaration = decl;
  resolved.Bindings.clear();
  for (const auto &item : decl->AssociatedTypes) {
    auto *binding = byName.at(item.Name);
    if (!binding)
      return reject(ref.NameLoc, "missing binding for '" + item.Name + "'");
    if (item.IsPer)
      return reject(binding->NameBegin, "per type is not supported on dyn traits");
    resolved.Bindings.push_back(*binding);
    // Bind the type tree in its lexical module, without instantiating an
    // implementation or reducing a nominal type to its layout.
    const auto *scope = getLexicalModule(binding->TypeBegin);
    auto syntax = binding->Value->toSyntax(binding->TypeBegin, binding->TypeEnd);
    auto bound = bindGenericSourceTypeSyntax(
        syntax, ref.TypeParameters, scope ? scope->SourceModule : CurrentModule,
        true);
    if (!bound)
      return reject(binding->TypeBegin, "cyclic associated type binding");
    bound = normalizeDynBinding(bound, ref.TypeParameters, diagnose);
    if (!bound)
      return nullptr;
    resolved.Bindings.back().Value = Type::fromSyntax(bound);
  }
  return result;
}

std::shared_ptr<FunctionDecl> Sema::specializeDynMethod(
    const DynTraitType &view, const FunctionDecl &method) {
  std::map<std::string, TypeSyntaxPtr> bindings;
  std::set<std::string> names;
  for (const auto &item : view.Trait.Bindings) {
    names.insert(item.Name);
    bindings[item.Name] = item.Value->toSyntax(item.TypeBegin, item.TypeEnd);
  }
  auto *scope = getDeclOwnerScope(view.Trait.Declaration);
  auto specialize = [&](const TypeSyntaxPtr &syntax) -> TypeSyntaxPtr {
    if (!syntax || bindings.empty())
      return syntax;
    auto bound = bindGenericSourceTypeSyntax(
        syntax, names, scope ? scope->SourceModule : nullptr);
    return bound ? bound->substitute(bindings) : nullptr;
  };
  std::vector<FunctionDecl::Arg> args;
  for (const auto &formal : method.Args) {
    auto arg = formal.clone();
    if (args.empty()) {
      arg.ResolvedType = view.withAttributes(formal.IsValueMutable, false);
    } else {
      arg.TypeSyntax = specialize(formal.TypeSyntax);
      if (arg.TypeSyntax)
        arg.Type = arg.TypeSyntax->toCanonicalString();
      arg.ResolvedType = resolveType(synthesizePhysicalTypeObject(arg, false));
    }
    args.push_back(std::move(arg));
  }
  auto signature = std::make_shared<FunctionDecl>(
      method.IsPub, method.Name, std::move(args), nullptr, method.ReturnType);
  signature->Loc = method.Loc;
  signature->Vis = method.Vis;
  signature->IsVariadic = method.IsVariadic;
  signature->IsUnsafe = method.IsUnsafe;
  signature->setReturnContract(method.ReturnContract);
  signature->ReturnTypeSyntax = specialize(method.ReturnTypeSyntax);
  if (signature->ReturnTypeSyntax)
    signature->ReturnType = signature->ReturnTypeSyntax->toCanonicalString();
  signature->syncReturnContractTypeCache();
  signature->ResolvedReturnType = resolveType(signature->ReturnTypeSyntax
      ? Type::fromSyntax(signature->ReturnTypeSyntax)
      : std::make_shared<UnitType>());
  return signature;
}

bool Sema::methodArgumentCompatible(const std::shared_ptr<Type> &formal,
                                    const std::shared_ptr<Type> &actual) {
  if (!isTypeCompatible(formal, actual))
    return false;
  auto expected = std::dynamic_pointer_cast<PrimitiveType>(resolveType(formal));
  auto supplied = std::dynamic_pointer_cast<PrimitiveType>(resolveType(actual));
  // PrimitiveType's legacy loose fallback must not admit an unsafe
  // signed-to-unsigned method argument (e.g. i32 to Document.find's usize).
  return !(expected && supplied && expected->isInteger() &&
           !expected->isSignedInteger() && supplied->isSignedInteger());
}

bool Sema::isStage1ConcreteMethodParameter(const FunctionDecl::Arg &arg) {
  return arg.Stage0DeclarationProvenanceComplete &&
         !arg.Stage0GenericValueRole && !arg.Stage0MorphicGenericRole;
}

std::shared_ptr<Type> Sema::checkDynTraitCall(
    MethodCallExpr *Met, const std::shared_ptr<Type> &objectType,
    CallArgumentRollbackGuard &methodCallRollback,
    const std::shared_ptr<Type> &stage0PreMutationReceiverType,
    const std::optional<ExplicitCedePreparedFacts> &stage0PreMutationReceiverFacts,
    const std::optional<Stage0CallSnapshot> &stage0PreMutationCallSnapshot) {
  if (auto view = std::dynamic_pointer_cast<DynTraitType>(objectType)) {
    const auto &traitName = view->Trait.Name;
    const auto *TD = view->Trait.Declaration;
    if (TD) {
      if (!validateDynTraitObjectSafety(*view, Met->Loc))
        return std::make_shared<UnresolvedType>("unknown");
      methodCallRollback.arm();
      Met->ResolvedFn = nullptr;
      Met->DynDispatch.reset();
      for (size_t slot = 0; slot < TD->Methods.size(); ++slot) {
        const auto &method = TD->Methods[slot];
        if (method->Name == Met->Method) {
          const size_t dynamicDiagnosticStart = DiagnosticEngine::records().size();
          auto M = specializeDynMethod(*view, *method);
          if (!Met->IsCompilerInternal &&
              !isDeclAccessible(method.get(), method->Vis, Met->Loc)) {
            error(Met, DiagID::ERR_METHOD_PRIVATE, Met->Method,
                  "trait " + traitName, getModuleName(CurrentModule));
          }
          if (method->IsUnsafe && !m_InUnsafeContext)
            error(Met, DiagID::ERR_UNSAFE_CALL_REQUIRES_CONTEXT, method->Name);
          const bool write = M->Args.front().IsValueMutable;
          auto plan = std::make_shared<DynMethodPlan>();
          plan->View = view;
          plan->Slot = slot;
          plan->Declaration = method.get();
          plan->Signature = M;
          plan->Writable = write;
          auto receiver = makeAccessPath(Met->Object.get());
          plan->Receiver = canonicalizeAccessPath(receiver);
          auto dispatch = llvm::make_scope_exit([&] {
            if (!m_D3SpeculativeCallDepth && !m_IsPrecomputingCaptures)
              SemanticEvidence::recordDyn(*view, Met->Loc, dynamicDiagnosticStart, plan.get());
          });
          auto receiverOp = write ? PALOperationClass::ExclusivePayloadBorrow
                                  : PALOperationClass::SharedPayloadBorrow;
          if (write) {
            if (!view->IsWritable ||
                !hasExplicitCallArgumentWriteSigil(Met->Object.get()) ||
                !getAccessCapability(Met->Object.get(), true).PayloadWritable ||
                !getAccessCapability(Met->Object.get()).PayloadWritable) {
              error(Met, DiagID::ERR_IMMUTABLE_MOD,
                    "Method '" + Met->Method +
                    "' requires a declared mutable payload capability and explicit '#'");
            } else {
              SymbolInfo *info = nullptr;
              if (receiver.RootID && CurrentScope->findSymbolByID(receiver.RootID, info))
                info->HasBeenMutated = true;
            }
          }
          if (plan->Receiver) {
            auto conflict = PALCheckerState.verifyOperation(plan->Receiver, receiverOp);
            if (conflict && !isBorrowAccessAuthorized(receiver, conflict->Path)) {
              error(Met, DiagID::ERR_BORROW_MUT, conflict->displayPath());
              recordPALConflict(Met, receiverOp, plan->Receiver, *conflict);
            }
          }
          if (m_EnableSignatureDrivenCallCede) {
            const size_t expectedArgs = M->Args.empty() ? 0 : M->Args.size() - 1;
            if (Met->Args.size() != expectedArgs && !M->IsVariadic)
              error(Met,
                    DiagID::ERR_SEMA_METHOD_EXPECTS_AT_LEAST_ARGUMENTS_GOT,
                    Met->Method, std::to_string(expectedArgs),
                    std::to_string(Met->Args.size()));
            bool dynamicFormalsEligible = expectedArgs > 0;
            for (size_t index = 1; index < M->Args.size(); ++index) {
              const auto &formal = M->Args[index];
              if (formal.DefaultValue || formal.IsInit ||
                  formal.IsRebindable || formal.IsValueMutable) {
                dynamicFormalsEligible = false;
                break;
              }
            }
            const bool signatureDynamicSlice =
                Met->Args.size() == expectedArgs &&
                !M->IsVariadic &&
                (M->Effect == EffectKind::None ||
                 M->Effect == EffectKind::Async) &&
                !M->ResolvedOutcomeTransition && M->LifeDependencies.empty() &&
                M->MemberDependencies.empty() && dynamicFormalsEligible &&
                !m_IsPrecomputingCaptures && m_D3SpeculativeCallDepth == 0;
            struct PendingDynamicCede {
              size_t Index = 0;
              std::shared_ptr<Type> ArgumentType;
              std::shared_ptr<Type> FormalType;
              bool RequireExplicitNamedSource = false;
            };
            std::vector<PendingDynamicCede> pendingDynamicCedes;
            std::vector<bool> plannedDynamicCede(Met->Args.size(), false);
            std::vector<PALOperationClass> operations;
            std::vector<bool> dynamicFormals(Met->Args.size(), false);
            std::vector<std::string> dynamicNames(Met->Args.size());
            for (size_t index = 0; index < Met->Args.size() &&
                                   index + 1 < M->Args.size();
                 ++index) {
              dynamicFormals[index] = M->Args[index + 1].IsCeded;
              dynamicNames[index] = M->Args[index + 1].Name;
            }
            if (SemanticEvidence::isCallTransferShadowEnabled() &&
                !M->Args.empty()) {
              Stage0CallTransactionItemInput receiverInput;
              receiverInput.Argument = Met->Object.get();
              receiverInput.ArgumentType = stage0PreMutationReceiverType;
              receiverInput.PreparedActual = stage0PreMutationReceiverFacts;
              // The audit transaction compares the declared Self formal
              // with the actual receiver. The view is not a concrete Self.
              receiverInput.FormalType = method->Args[0].ResolvedType
                  ? method->Args[0].ResolvedType
                  : resolveType(synthesizePhysicalTypeObject(method->Args[0]), false);
              receiverInput.FormalIsCeded = M->Args[0].IsCeded;
              receiverInput.FormalDeclaration =
                  buildStage0FormalDeclarationFacts(&M->Args[0]);
              receiverInput.FormalIndex = 1;
              std::vector<Stage0CallTransactionItemInput>
                  transactionArguments;
              for (size_t index = 0; index < Met->Args.size() &&
                                     index + 1 < M->Args.size();
                   ++index) {
                Stage0CallTransactionItemInput input;
                input.Argument = Met->Args[index].get();
                input.FormalType =
                    M->Args[index + 1].ResolvedType
                        ? M->Args[index + 1].ResolvedType
                        : resolveType(Sema::synthesizePhysicalTypeObject(
                                          M->Args[index + 1]),
                                      false);
                input.FormalIsCeded = M->Args[index + 1].IsCeded;
                input.FormalIsInit = M->Args[index + 1].IsInit;
                input.FormalDeclaration = buildStage0FormalDeclarationFacts(
                    &M->Args[index + 1]);
                input.ArgumentIndex = static_cast<unsigned>(index + 1);
                input.FormalIndex = static_cast<unsigned>(index + 2);
                transactionArguments.push_back(std::move(input));
              }
              recordExplicitCedeStage0Transaction(
                  Met, traitName + "::" + Met->Method,
                  CallTransferRoute::DynamicTraitMethod,
                  std::move(receiverInput),
                  std::move(transactionArguments),
                  &*stage0PreMutationCallSnapshot,
                  static_cast<unsigned>(expectedArgs),
                  static_cast<unsigned>(Met->Args.size()),
                  Met->Args.size() == expectedArgs);
            }
            if (!preflightExplicitCallCedeAliases(
                    Met->Args, dynamicFormals, dynamicNames)) {
              markExplicitCedeStage0RouteValidationComplete(Met);
              return toka::Type::fromString("unknown");
            }
            for (size_t i = 0; i < Met->Args.size() && i < expectedArgs; ++i) {
              Met->Args[i] = foldGenericConstant(std::move(Met->Args[i]));
              const auto &param = M->Args[i + 1];
              auto expectedTy =
                  param.ResolvedType
                      ? param.ResolvedType
                      : resolveType(Sema::synthesizePhysicalTypeObject(param));
              bool allowSuffix = m_AllowPermissionSuffix;
              m_AllowPermissionSuffix = true;
              auto argTy = checkExpr(Met->Args[i].get(), expectedTy);
              m_AllowPermissionSuffix = allowSuffix;
              projectOwnedStringView(Met->Args[i], argTy, expectedTy);
              const bool stage1ExplicitDynamicParameter =
                  m_EnableStage1ExplicitCallerCede &&
                  isStage1ConcreteMethodParameter(param);
              if (signatureDynamicSlice && param.IsCeded) {
                if (Met->Args.size() == 1) {
                  elaborateSignatureDrivenCedeArgument(
                      Met->Args[i], argTy, expectedTy, true,
                      stage1ExplicitDynamicParameter);
                } else if (elaborateSignatureDrivenCedeArgument(
                               Met->Args[i], argTy, expectedTy, false,
                               stage1ExplicitDynamicParameter)) {
                  plannedDynamicCede[i] = true;
                  pendingDynamicCedes.push_back(
                      {i, argTy, expectedTy, stage1ExplicitDynamicParameter});
                }
              }
              AccessPath dynamicArgPath =
                  canonicalizeAccessPath(makeAccessPath(Met->Args[i].get()));
              plan->Arguments.push_back(dynamicArgPath);
              plan->Consumed.push_back(param.IsCeded);
              auto access = param.IsCeded ? PALOperationClass::Invalidation
                          : param.IsValueMutable ? PALOperationClass::ExclusivePayloadBorrow
                          : param.IsRebindable ? PALOperationClass::HandleRebind
                                               : PALOperationClass::SharedPayloadBorrow;
              operations.push_back(access);
              auto *actual = Met->Args[i].get();
              if (dynamicArgPath) {
                auto overlap = [&](const AccessPath &path, PALOperationClass prior) {
                  if (path && PALCheckerState.pathsOverlap(path, dynamicArgPath) &&
                      PALCheckerState.operationsConflict(prior, access))
                    error(actual, DiagID::ERR_CALL_ARGUMENT_ALIAS_CONFLICT,
                          dynamicArgPath.toLegacyString(), path.toLegacyString());
                };
                overlap(plan->Receiver, receiverOp);
                for (size_t prior = 0; prior < i; ++prior)
                  overlap(plan->Arguments[prior], operations[prior]);
                auto conflict = PALCheckerState.verifyOperation(dynamicArgPath, access);
                if (conflict && !isBorrowAccessAuthorized(makeAccessPath(actual),
                                                           conflict->Path)) {
                  error(actual, DiagID::ERR_CALL_ARGUMENT_ALIAS_CONFLICT,
                        dynamicArgPath.toLegacyString(), conflict->displayPath());
                  recordPALConflict(actual, access, dynamicArgPath, *conflict);
                }
              }
              if (!param.IsCeded) {
                if (dynamic_cast<CedeExpr *>(actual))
                  error(actual, DiagID::ERR_SEMA_CEDE_ARGUMENT_TO_BORROWED_PARAMETER,
                        getPathString(actual), param.Name);
                const auto declared = getAccessCapability(actual, true);
                const auto effective = getAccessCapability(actual);
                const auto intent = getAccessIntent(actual);
                if ((param.IsValueMutable && (!declared.PayloadWritable ||
                        !effective.PayloadWritable || !intent.PayloadWrite)) ||
                    (param.IsRebindable && (!declared.HandleRebindable ||
                        !effective.HandleRebindable || !intent.HandleRebind)))
                  error(actual, DiagID::ERR_IMMUTABLE_MOD, param.Name);
                validateCallArgumentMutSigil(actual, param.IsValueMutable,
                                             param.Name, param.Loc, Met->Loc, i);
              }
              auto *callerCede =
                  dynamic_cast<CedeExpr *>(Met->Args[i].get());
              const bool namedStage1Source =
                  stage1ExplicitDynamicParameter && param.IsCeded &&
                  callerCede == nullptr &&
                  isStage1NamedSource(Met->Args[i].get());
              const bool cedeExempt = param.IsCeded && !namedStage1Source &&
                                      (canImplicitlyPassToCede(argTy) ||
                                       canPreserveBareSignatureCede(argTy));
              const bool callerCeded =
                  callerCede != nullptr ||
                  (i < plannedDynamicCede.size() && plannedDynamicCede[i]);
              if (param.IsCeded && !callerCeded && !cedeExempt) {
                error(Met->Args[i].get(),
                      DiagID::ERR_SEMA_ARGUMENT_MUST_BE_EXPLICITLY_PASSED_WITH_C);
                if (param.Loc.isValid())
                  DiagnosticEngine::report(param.Loc, DiagID::NOTE_GENERIC,
                                           "cede parameter declared here");
              }
              if (param.IsCeded) {
                const std::string subject =
                    getPathString(Met->Args[i].get());
                const auto evidenceV2 =
                    classifyCedeEvidenceV2(Met->Args[i].get(), argTy);
                recordDecision(
                    Met->Args[i].get(), SemanticRuleID::OwnCede001,
                    SemanticOperation::CedeObligation,
                    (!callerCeded && !cedeExempt) ? SemanticDecision::Reject
                                                 : SemanticDecision::Allow,
                    (!callerCeded && !cedeExempt)
                        ? SemanticReason::MissingExplicitCede
                        : SemanticReason::CedeConsumed,
                    subject, param.Name, param.Loc);
                SemanticEvidence::recordCedeObligation(
                    CedeObligationStage::CallerTransfer,
                    (!callerCeded && !cedeExempt)
                        ? CedeObligationStatus::Violated
                        : CedeObligationStatus::Fulfilled,
                    (!callerCeded && !cedeExempt)
                        ? SemanticReason::MissingExplicitCede
                        : SemanticReason::CedeConsumed,
                    subject, param.Name, Met->Args[i]->Loc,
                    param.Loc, evidenceV2.Spelling, evidenceV2.Transfer,
                    evidenceV2.Source);
              }
              if (M->Effect == EffectKind::Async) {
                checkStartBoundaryArgument(
                    Met->Args[i].get(), argTy, param.IsCeded,
                    callerCede != nullptr ||
                        (i < plannedDynamicCede.size() &&
                         plannedDynamicCede[i]),
                    param.Name, param.Loc);
              }
              if (expectedTy && expectedTy->isRawPointer() &&
                  isUnnarrowedBareNullableRawExpr(Met->Args[i].get())) {
                error(Met->Args[i].get(), DiagID::ERR_MORPHOLOGY_MISMATCH,
                      expectedTy->IsNullable ? "?" : "*", "value");
              } else if (!methodArgumentCompatible(expectedTy, argTy) ||
                         !planDynArgument(Met->DynArguments, i, actual, argTy,
                                          expectedTy, param.IsValueMutable)) {
                const auto failureStart = DiagnosticEngine::records().size();
                error(Met->Args[i].get(),
                      DiagID::ERR_SEMA_TYPE_MISMATCH_IN_METHOD_ARGUMENT_EXPECTED,
                      std::to_string(i + 1),
                      M->Args[i + 1].Type == "usize" ? "usize" : expectedTy->toString(),
                      argTy->toString());
                recordRejectedDynArgument(actual, argTy, expectedTy,
                                          param.IsValueMutable, failureStart);
              }
            }
            if (!pendingDynamicCedes.empty()) {
              const auto &records = DiagnosticEngine::records();
              const bool dynamicHasError =
                  std::any_of(records.begin() +
                                  std::min(dynamicDiagnosticStart,
                                           records.size()),
                              records.end(), [](const auto &record) {
                                return record.Level == DiagLevel::Error;
                              });
              if (!dynamicHasError) {
                for (const auto &pending : pendingDynamicCedes)
                  elaborateSignatureDrivenCedeArgument(
                      Met->Args[pending.Index], pending.ArgumentType,
                      pending.FormalType, true,
                      pending.RequireExplicitNamedSource);
              }
            }
          }
          if (SemanticEvidence::isCallTransferShadowEnabled()) {
            const size_t formalArgs = M->Args.empty() ? 0 : M->Args.size() - 1;
            if (!m_EnableSignatureDrivenCallCede && !M->Args.empty()) {
              Stage0CallTransactionItemInput receiverInput;
              receiverInput.Argument = Met->Object.get();
              receiverInput.ArgumentType = stage0PreMutationReceiverType;
              receiverInput.PreparedActual = stage0PreMutationReceiverFacts;
              // The audit transaction compares the declared Self formal
              // with the actual receiver. The view is not a concrete Self.
              receiverInput.FormalType = method->Args[0].ResolvedType
                  ? method->Args[0].ResolvedType
                  : resolveType(synthesizePhysicalTypeObject(method->Args[0]), false);
              receiverInput.FormalIsCeded = M->Args[0].IsCeded;
              receiverInput.FormalDeclaration =
                  buildStage0FormalDeclarationFacts(&M->Args[0]);
              receiverInput.FormalIndex = 1;
              std::vector<Stage0CallTransactionItemInput>
                  transactionArguments;
              for (size_t index = 0; index < Met->Args.size() &&
                                     index < formalArgs;
                   ++index) {
                const auto &param = M->Args[index + 1];
                Stage0CallTransactionItemInput input;
                input.Argument = Met->Args[index].get();
                input.FormalType =
                    param.ResolvedType
                        ? param.ResolvedType
                        : resolveType(
                              Sema::synthesizePhysicalTypeObject(param),
                              false);
                input.FormalIsCeded = param.IsCeded;
                input.FormalIsInit = param.IsInit;
                input.FormalDeclaration =
                    buildStage0FormalDeclarationFacts(&param);
                input.ArgumentIndex = static_cast<unsigned>(index + 1);
                input.FormalIndex = static_cast<unsigned>(index + 2);
                transactionArguments.push_back(std::move(input));
              }
              recordExplicitCedeStage0Transaction(
                  Met, traitName + "::" + Met->Method,
                  CallTransferRoute::DynamicTraitMethod,
                  std::move(receiverInput),
                  std::move(transactionArguments),
                  &*stage0PreMutationCallSnapshot,
                  static_cast<unsigned>(formalArgs),
                  static_cast<unsigned>(Met->Args.size()),
                  Met->Args.size() == formalArgs);
            }
            for (size_t i = 0; i < Met->Args.size() && i < formalArgs; ++i) {
              const auto &param = M->Args[i + 1];
              auto expectedTy = param.ResolvedType
                                    ? param.ResolvedType
                                    : resolveType(
                                          Sema::synthesizePhysicalTypeObject(
                                              param));
              // Dynamic-trait dispatch does not otherwise evaluate its
              // arguments in this legacy route.  Shadow collection must
              // therefore query already-known syntax/scope facts instead
              // of calling checkExpr and committing ownership state.
              auto argTy = queryShadowCallArgumentType(Met->Args[i].get(),
                                                       expectedTy);
              const bool legacyCedeExempt =
                  param.IsCeded && canImplicitlyPassToCede(argTy);
              recordShadowCallTransfer(
                  Met, Met->ShadowArgumentTransfers,
                  static_cast<unsigned>(i + 1),
                  static_cast<unsigned>(i + 2), Met->Args[i].get(), argTy,
                  expectedTy, param.IsCeded, param.IsInit, false, false,
                  legacyCedeExempt,
                  CallTransferRoute::DynamicTraitMethod,
                  traitName + "::" + Met->Method, param.Name, param.Loc,
                  M->Effect == EffectKind::Async,
                  CallExecutionBoundary::None,
                  buildStage0FormalDeclarationFacts(&param));
            }
          }
          markExplicitCedeStage0RouteValidationComplete(Met);
          const auto &records = DiagnosticEngine::records();
          if (std::any_of(records.begin() + dynamicDiagnosticStart, records.end(),
                          [](const auto &d) { return d.Level == DiagLevel::Error; }))
            return M->ResolvedReturnType; // Recover the result, never publish a rejected plan.
          auto result = M->ResolvedReturnType;
          if ((result->isReference() || hasBorrowedValueFields(result)) &&
              M->LifeDependencies.empty() && M->MemberDependencies.empty()) {
            error(Met, DiagID::ERR_GENERIC_SEMA,
                  "borrowed dyn method result requires a declared dependency");
            return std::make_shared<UnresolvedType>("unknown");
          }
          for (const auto &route : M->ReturnContract.Routes) {
            for (const auto &dep : route.Sources) {
              auto formal = std::find_if(M->Args.begin(), M->Args.end(),
                  [&](const auto &arg) { return arg.Name == dep.Root; });
              if (formal == M->Args.end() || formal->IsCeded)
                continue;
              const size_t index = formal - M->Args.begin();
              Expr *source = !index ? Met->Object.get()
                           : index <= Met->Args.size() ? Met->Args[index - 1].get()
                                                      : nullptr;
              if (!source || getDependencyPathString(source).empty()) {
                error(Met, DiagID::ERR_BORROW_LIFETIME, M->Name, dep.Root);
                return std::make_shared<UnresolvedType>("unknown");
              }
            }
          }
          Met->DynDispatch = plan;
          Met->ResolvedFn = M.get();
          Met->ResolvedType = result;
          applyMethodDependencies(Met, M.get(), result);
          return result;
        }
      }
      error(Met, DiagID::ERR_NO_SUCH_MEMBER, view->toString(), Met->Method);
      return std::make_shared<UnresolvedType>("unknown");
    }
  }

  return nullptr;
}

} // namespace toka
