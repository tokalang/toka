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
#include "toka/AST.h"

#include "toka/DiagnosticEngine.h"
#include "toka/HandleGrammarAudit.h"
#include "toka/Sema.h"
#include "toka/Type.h"
#include "toka/Parser.h"
#include <cctype>
#include <functional>
#include <iostream>
#include <set>
#include <string>

namespace toka {

// Helper to get location
static SourceLocation getLoc(ASTNode *Node) { return Node->Loc; }

bool Sema::hasCanonicalOwningStringStorage(const std::shared_ptr<Type> &type) const {
  // This is the existing compiler-owned string contract (not "has a Drop",
  // or "has no recorded dependencies"). Bind it to the resolver's exact
  // declaration; a same-spelled user type must take the structural path.
  auto shape = std::dynamic_pointer_cast<ShapeType>(type);
  auto *declaration = shape ? shape->Decl : nullptr;
  if (!declaration || !shape->GenericArgs.empty() ||
      !declaration->GenericParams.empty() || declaration->InstantiationTemplate ||
      !declaration->NominalId)
    return false;
  auto found = DeclarationLexicalScopes.find(declaration);
  const auto *module = found == DeclarationLexicalScopes.end() ? nullptr : found->second;
  if (!module || !module->IsTrustedSystemModule || !module->ShadowCoordinateKnown ||
      module->ShadowCrateId.empty() || module->ShadowLogicalModulePath != "core/string")
    return false;
  auto local = module->Shapes.find("string");
  if (local == module->Shapes.end() || local->second != declaration ||
      *declaration->NominalId != NominalShapeId::fromResolverCoordinate(
          module->ShadowCrateId, "core/string", "string", 0))
    return false;
  // Reject cold/inconsistent declarations rather than guessing a native ABI.
  // The representation check does not grant this role to other declarations.
  if (!declaration->HasExplicitDrop || declaration->Members.size() != 3)
    return false;
  const auto &buffer = declaration->Members[0].ResolvedType;
  const auto &length = declaration->Members[1].ResolvedType;
  const auto &capacity = declaration->Members[2].ResolvedType;
  if (!buffer || !buffer->isRawPointer() || !buffer->IsNullable ||
      !buffer->getPointeeType() || !buffer->getPointeeType()->isSlice() ||
      !buffer->getPointeeType()->getArrayElementType() ||
      !buffer->getPointeeType()->getArrayElementType()->isInteger() ||
      !length || !length->isInteger() || !capacity || !capacity->isInteger())
    return false;
  return true;
}

static bool isAnonymousRecord(const std::shared_ptr<toka::Type> &type) {
  if (!type) return false;
  auto shapeT = std::dynamic_pointer_cast<toka::ShapeType>(type);
  if (!shapeT) return false;
  return shapeT->Name.rfind("__Toka_Anon_Rec_", 0) == 0;
}

// A resolved generic argument belongs to the caller's lexical context.  Any
// unresolved leaf it still contains is therefore a caller type parameter, not
// a name that a nested generic's substitution scope may capture.  Preserve
// that distinction on the semantic Type graph before cloning/substitution.
static void markCallerBoundTypeLeaves(
    const std::shared_ptr<toka::Type> &type,
    const std::set<std::string> &declaredParameters,
    std::set<const toka::Type *> &visited) {
  if (!type || !visited.insert(type.get()).second)
    return;
  if (auto *dyn = dynamic_cast<DynTraitType *>(type.get())) {
    for (const auto &item : dyn->Trait.Bindings)
      markCallerBoundTypeLeaves(item.Value, declaredParameters, visited);
    return;
  }
  if (auto shape = std::dynamic_pointer_cast<toka::ShapeType>(type)) {
    const bool isCallerParameter =
        declaredParameters.count(shape->Name) != 0 ||
        (!shape->Name.empty() && shape->Name.front() == '\'' &&
         declaredParameters.count(shape->Name.substr(1)) != 0);
    if (!shape->Decl && shape->GenericArgs.empty() && isCallerParameter)
      shape->BypassesCurrentTypeAlias = true;
    for (const auto &argument : shape->GenericArgs)
      markCallerBoundTypeLeaves(argument, declaredParameters, visited);
    return;
  }
  if (type->isPointer()) {
    markCallerBoundTypeLeaves(type->getPointeeType(), declaredParameters,
                              visited);
    return;
  }
  if (auto array = std::dynamic_pointer_cast<toka::ArrayType>(type)) {
    markCallerBoundTypeLeaves(array->ElementType, declaredParameters, visited);
    return;
  }
  if (auto slice = std::dynamic_pointer_cast<toka::SliceType>(type)) {
    markCallerBoundTypeLeaves(slice->ElementType, declaredParameters, visited);
    return;
  }
  if (auto uninit = std::dynamic_pointer_cast<toka::UninitType>(type)) {
    markCallerBoundTypeLeaves(uninit->InnerType, declaredParameters, visited);
    return;
  }
  if (auto outcome = std::dynamic_pointer_cast<toka::MissOutcomeType>(type)) {
    markCallerBoundTypeLeaves(outcome->PayloadType, declaredParameters,
                              visited);
    return;
  }
  if (auto place = std::dynamic_pointer_cast<toka::PlaceOutcomeType>(type)) {
    markCallerBoundTypeLeaves(place->ItemType, declaredParameters, visited);
    return;
  }
  if (auto function = std::dynamic_pointer_cast<toka::FunctionType>(type)) {
    for (const auto &parameter : function->ParamTypes)
      markCallerBoundTypeLeaves(parameter, declaredParameters, visited);
    markCallerBoundTypeLeaves(function->ReturnType, declaredParameters,
                              visited);
    return;
  }
  if (auto function = std::dynamic_pointer_cast<toka::DynFnType>(type)) {
    for (const auto &parameter : function->ParamTypes)
      markCallerBoundTypeLeaves(parameter, declaredParameters, visited);
    markCallerBoundTypeLeaves(function->ReturnType, declaredParameters,
                              visited);
  }
}

static void markCallerBoundTypeLeaves(
    const std::shared_ptr<toka::Type> &type,
    const std::set<std::string> &declaredParameters) {
  std::set<const toka::Type *> visited;
  markCallerBoundTypeLeaves(type, declaredParameters, visited);
}

static bool containsDeferredTypeParameter(
    const std::shared_ptr<toka::Type> &type,
    std::set<const toka::Type *> &visited) {
  if (!type || !visited.insert(type.get()).second)
    return false;
  if (auto *dyn = dynamic_cast<DynTraitType *>(type.get())) {
    for (const auto &item : dyn->Trait.Bindings)
      if (containsDeferredTypeParameter(item.Value, visited))
        return true;
    return false;
  }
  if (auto shape = std::dynamic_pointer_cast<toka::ShapeType>(type)) {
    if (shape->BypassesCurrentTypeAlias)
      return true;
    for (const auto &argument : shape->GenericArgs) {
      if (containsDeferredTypeParameter(argument, visited))
        return true;
    }
    return false;
  }
  if (type->isPointer())
    return containsDeferredTypeParameter(type->getPointeeType(), visited);
  if (auto array = std::dynamic_pointer_cast<toka::ArrayType>(type))
    return containsDeferredTypeParameter(array->ElementType, visited);
  if (auto slice = std::dynamic_pointer_cast<toka::SliceType>(type))
    return containsDeferredTypeParameter(slice->ElementType, visited);
  if (auto uninit = std::dynamic_pointer_cast<toka::UninitType>(type))
    return containsDeferredTypeParameter(uninit->InnerType, visited);
  if (auto outcome = std::dynamic_pointer_cast<toka::MissOutcomeType>(type))
    return containsDeferredTypeParameter(outcome->PayloadType, visited);
  if (auto place = std::dynamic_pointer_cast<toka::PlaceOutcomeType>(type))
    return containsDeferredTypeParameter(place->ItemType, visited);
  if (auto function = std::dynamic_pointer_cast<toka::FunctionType>(type)) {
    for (const auto &parameter : function->ParamTypes) {
      if (containsDeferredTypeParameter(parameter, visited))
        return true;
    }
    return containsDeferredTypeParameter(function->ReturnType, visited);
  }
  if (auto function = std::dynamic_pointer_cast<toka::DynFnType>(type)) {
    for (const auto &parameter : function->ParamTypes) {
      if (containsDeferredTypeParameter(parameter, visited))
        return true;
    }
    return containsDeferredTypeParameter(function->ReturnType, visited);
  }
  return false;
}

static bool containsDeferredTypeParameter(
    const std::shared_ptr<toka::Type> &type) {
  std::set<const toka::Type *> visited;
  return containsDeferredTypeParameter(type, visited);
}

static void appendAnonymousRecordKeyPart(std::string &key,
                                         const std::string &part) {
  key += std::to_string(part.size());
  key += ':';
  key += part;
  key += ';';
}

static std::string
anonymousRecordSemanticKey(const std::vector<ShapeMember> &members) {
  std::string key = "anonymous-record:" + std::to_string(members.size()) + ";";
  for (const auto &member : members) {
    appendAnonymousRecordKeyPart(key, member.Name);
    appendAnonymousRecordKeyPart(
        key, member.ResolvedType ? member.ResolvedType->canonicalIdentity()
                                 : "null");
  }
  return key;
}

void Sema::reportHandleGrammarViolation(SourceLocation loc,
                                       const std::shared_ptr<toka::Type> &type,
                                       HandleGrammarViolation violation) {
  std::string typeStr = type ? type->toString() : "unknown";
  switch (violation) {
  case HandleGrammarViolation::InvalidManagedLayerOrder:
    DiagnosticEngine::report(loc, DiagID::ERR_ILLEGAL_HANDLE_ORDER, typeStr);
    break;
  case HandleGrammarViolation::ExceededManagedDepth:
  case HandleGrammarViolation::ExceededBorrowDepth:
    DiagnosticEngine::report(loc, DiagID::ERR_EXCEEDED_HANDLE_DEPTH, typeStr);
    break;
  case HandleGrammarViolation::MixedManagedRaw:
    DiagnosticEngine::report(loc, DiagID::ERR_MIXED_HANDLE_RAW, typeStr);
    break;
  case HandleGrammarViolation::ParamHandleDepthForbidden:
    DiagnosticEngine::report(loc, DiagID::ERR_PARAM_HANDLE_DEPTH_FORBIDDEN,
                             "param", typeStr,
                             type ? type->getSoulName() : "T");
    break;
  default:
    break;
  }
  markHandleGrammarRejected(type);
  HasError = true;
}

bool Sema::validateHandleGrammar(SourceLocation loc,
                                 const std::shared_ptr<toka::Type> &type) {
  if (!type)
    return true;
  auto issue = toka::Type::findHandleGrammarIssueRecursive(type);
  if (issue.has_value() && issue->Violation != HandleGrammarViolation::None) {
    reportHandleGrammarViolation(loc, issue->OffendingType ? issue->OffendingType : type, issue->Violation);
    return false;
  }
  return true;
}

bool Sema::containsInternalPlaceOutcome(
    const std::shared_ptr<toka::Type> &type) const {
  std::set<const toka::Type *> visited;
  std::function<bool(const std::shared_ptr<toka::Type> &)> contains =
      [&](const std::shared_ptr<toka::Type> &current) -> bool {
    if (!current || !visited.insert(current.get()).second)
      return false;
    if (current->isPlaceOutcome())
      return true;
    if (auto *dyn = dynamic_cast<DynTraitType *>(current.get()))
      for (const auto &binding : dyn->Trait.Bindings)
        if (contains(binding.Value))
          return true;
    if (auto shape = std::dynamic_pointer_cast<ShapeType>(
            current->getSoulType())) {
      for (const auto &argument : shape->GenericArgs) {
        if (contains(argument))
          return true;
      }
    }
    if (current->isPointer() && contains(current->getPointeeType()))
      return true;
    if (auto array = std::dynamic_pointer_cast<ArrayType>(current))
      return contains(array->ElementType);
    if (auto slice = std::dynamic_pointer_cast<SliceType>(current))
      return contains(slice->ElementType);
    if (auto uninit = std::dynamic_pointer_cast<UninitType>(current))
      return contains(uninit->InnerType);
    if (auto outcome = std::dynamic_pointer_cast<MissOutcomeType>(current))
      return contains(outcome->PayloadType);
    if (auto function = std::dynamic_pointer_cast<FunctionType>(current)) {
      for (const auto &parameter : function->ParamTypes) {
        if (contains(parameter))
          return true;
      }
      return contains(function->ReturnType);
    }
    if (auto function = std::dynamic_pointer_cast<DynFnType>(current)) {
      for (const auto &parameter : function->ParamTypes) {
        if (contains(parameter))
          return true;
      }
      return contains(function->ReturnType);
    }
    return false;
  };
  return contains(type);
}

bool Sema::validateAliasTarget(SourceLocation loc,
                               const std::string &aliasName,
                               const TypeSyntaxPtr &targetSyntax,
                               const std::shared_ptr<toka::Type> &targetType) {
  if (targetSyntax) {
    TypeSyntaxPtr cur = targetSyntax;
    while (cur && cur->NodeKind == TypeSyntax::Kind::Morphology) {
      std::string rootMorph = cur->Text;
      DiagnosticEngine::report(loc, DiagID::ERR_ALIAS_ROOT_HANDLE_MORPHOLOGY,
                               aliasName, rootMorph);
      HasError = true;
      return false;
    }
  }

  if (targetType && (targetType->isPointer() || targetType->isSmartPointer() ||
                     targetType->isReference())) {
    std::string rootMorph = targetType->isUniquePtr() ? "^" :
                            targetType->isSharedPtr() ? "~" :
                            targetType->isReference() ? "&" : "*";
    DiagnosticEngine::report(loc, DiagID::ERR_ALIAS_ROOT_HANDLE_MORPHOLOGY,
                             aliasName, rootMorph);
    HasError = true;
    return false;
  }

  if (targetType) {
    if (!validateHandleGrammar(loc, targetType))
      return false;
  }
  return true;
}

bool Sema::validateParameterHandleChain(
    SourceLocation loc, const std::string &paramName,
    const BindingPermission &permission,
    const std::shared_ptr<toka::Type> &physicalType,
    const TypeSyntaxPtr &typeSyntax, bool hadRejectedTypeSideMorphology) {
  if (hadRejectedTypeSideMorphology)
    return false;

  if (physicalType) {
    auto issue = toka::Type::findHandleGrammarIssueRecursive(physicalType);
    if (issue.has_value() && issue->Violation != HandleGrammarViolation::None) {
      reportHandleGrammarViolation(
          loc, issue->OffendingType ? issue->OffendingType : physicalType,
          issue->Violation);
      return false;
    }
  }

  if (permission.HandleLayers.size() <= 1)
    return true;

  bool allRawLayers = !permission.HandleLayers.empty();
  for (const auto &layer : permission.HandleLayers) {
    if (layer.Morphology != BindingMorphology::Raw) {
      allRawLayers = false;
      break;
    }
  }
  if (allRawLayers) {
    if (!physicalType)
      return true;
    auto prof = toka::Type::classifyHandleGrammar(physicalType);
    if (prof.continuousRawDepth > 0 && !prof.crossesManagedRawBoundary &&
        prof.continuousManagedDepth == 0) {
      return true;
    }
  }

  std::string rootChain;
  for (const auto &layer : permission.HandleLayers) {
    switch (layer.Morphology) {
    case BindingMorphology::Raw:
      rootChain += layer.Nullable ? "?" : "*";
      break;
    case BindingMorphology::Unique: rootChain += "^"; break;
    case BindingMorphology::Shared: rootChain += "~"; break;
    case BindingMorphology::Reference: rootChain += "&"; break;
    case BindingMorphology::None: break;
    }
  }

  const auto &kept = permission.HandleLayers.back();
  std::string suggestedMorph;
  switch (kept.Morphology) {
  case BindingMorphology::Raw:
    suggestedMorph += kept.Nullable ? "?" : "*";
    break;
  case BindingMorphology::Unique: suggestedMorph += "^"; break;
  case BindingMorphology::Shared: suggestedMorph += "~"; break;
  case BindingMorphology::Reference: suggestedMorph += "&"; break;
  case BindingMorphology::None: break;
  }

  const std::string cleanName = toka::Type::stripMorphology(paramName);
  const std::string soul =
      typeSyntax ? typeSyntax->toCanonicalString()
                 : (physicalType ? physicalType->getSoulName() : "T");
  DiagnosticEngine::report(
      loc, DiagID::ERR_PARAM_HANDLE_DEPTH_FORBIDDEN, cleanName, rootChain,
      suggestedMorph + cleanName + ": " + soul);
  HasError = true;
  return false;
}

std::shared_ptr<toka::Type>
Sema::lowerAliasTarget(const AliasInfo &alias) const {
  auto res = alias.TargetSyntax ? toka::Type::fromSyntax(alias.TargetSyntax)
                                : toka::Type::fromString(alias.Target);
  if (res) {
    SyntaxOrigin origin = (CurrentModule && CurrentModule->IsInterface) ? SyntaxOrigin::TKIImport : SyntaxOrigin::SourceSurface;
    recordHandleGrammarAudit(res, origin, {FormationPhase::AliasExpansion},
                             alias.Target, "", "");
  }
  return res;
}

std::shared_ptr<toka::Type> Sema::instantiateAliasTarget(
    const AliasInfo &alias,
    const std::vector<std::shared_ptr<toka::Type>> &arguments) const {
  auto target = lowerAliasTarget(alias);
  if (!target || alias.GenericParams.size() != arguments.size())
    return target;

  std::map<std::string, std::shared_ptr<toka::Type>> replacements;
  for (size_t i = 0; i < alias.GenericParams.size(); ++i) {
    const std::string &name = alias.GenericParams[i].Name;
    replacements.emplace(name, arguments[i]);
    if (!name.empty() && name.front() == '\'')
      replacements.emplace(name.substr(1), arguments[i]);
  }
  auto res = target->substitute(replacements);
  if (res) {
    recordHandleGrammarAudit(res, SyntaxOrigin::SourceSurface, {FormationPhase::AliasExpansion, FormationPhase::GenericInstance},
                             alias.Target, "", "");
  }
  return res;
}

bool areStructsStructurallyCompatible(Sema *sema, const std::string &targetName, const std::string &sourceName) {
  auto targetIt = sema->ShapeMap.find(targetName);
  auto sourceIt = sema->ShapeMap.find(sourceName);
  if (targetIt == sema->ShapeMap.end() || sourceIt == sema->ShapeMap.end()) {
    return false;
  }
  ShapeDecl* targetDecl = targetIt->second;
  ShapeDecl* sourceDecl = sourceIt->second;
  if (!targetDecl || !sourceDecl) return false;
  
  if (targetDecl->Kind != ShapeKind::Struct || sourceDecl->Kind != ShapeKind::Struct) {
    return false;
  }
  
  if (targetDecl->Members.size() != sourceDecl->Members.size()) {
    return false;
  }
  
  for (size_t i = 0; i < targetDecl->Members.size(); ++i) {
    const auto &tMem = targetDecl->Members[i];
    const auto &sMem = sourceDecl->Members[i];
    
    // Field names must match exactly under strict order-equality
    if (tMem.Name != sMem.Name) {
      return false;
    }
    
    auto tType = Sema::getPhysicalType(tMem);
    auto sType = Sema::getPhysicalType(sMem);
    
    if (!sema->isTypeCompatible(tType, sType) ||
        !sema->preservesIndirectionWriteMonotonicity(tType, sType)) {
      return false;
    }
  }
  return true;
}

static int numericTypeBitWidth(const std::string &name) {
  if (name == "i8" || name == "u8" || name == "char")
    return 8;
  if (name == "i16" || name == "u16")
    return 16;
  if (name == "i32" || name == "u32" || name == "f32")
    return 32;
  if (name == "i64" || name == "u64" || name == "f64")
    return 64;
  if (name == "usize" || name == "isize" || name == "Addr" ||
      name == "OAddr") {
    if (!toka::Parser::TargetTriple.empty()) {
      const std::string &triple = toka::Parser::TargetTriple;
      const bool is32 =
          triple.find("wasm32") != std::string::npos ||
          triple.find("i386") != std::string::npos ||
          triple.find("i686") != std::string::npos ||
          (triple.find("arm") != std::string::npos &&
           triple.find("64") == std::string::npos &&
           triple.find("armv8") == std::string::npos);
      if (is32)
        return 32;
    }
    return 64;
  }
  return 0;
}

bool Sema::preservesIndirectionWriteMonotonicity(
    const std::shared_ptr<toka::Type> &Target,
    const std::shared_ptr<toka::Type> &Source,
    bool behindIndirection) {
  auto t = resolveType(Target, false);
  auto s = resolveType(Source, false);
  if (!t || !s || t->isUnknown() || s->isUnknown() || s->isNever())
    return true;

  if (t->isPointer() || t->isSmartPointer() || t->isReference()) {
    if (s->isNullType())
      return t->isRawPointer() && t->IsNullable;
    if (!(s->isPointer() || s->isSmartPointer() || s->isReference()))
      return false;
    if (t->typeKind != s->typeKind)
      return false;
    if (behindIndirection) {
      if (t->IsWritable && (!s->IsWritable || s->IsBlocked))
        return false;
      if (t->IsNullable != s->IsNullable)
        return false;
    } else {
      if (!t->IsNullable && s->IsNullable)
        return false;
    }
    return preservesIndirectionWriteMonotonicity(
        t->getPointeeType(), s->getPointeeType(), /*behindIndirection=*/true);
  }

  if (behindIndirection && t->IsWritable && (!s->IsWritable || s->IsBlocked))
    return false;

  if (t->isSlice() || s->isSlice()) {
    auto tSl = std::dynamic_pointer_cast<toka::SliceType>(t);
    auto sSl = std::dynamic_pointer_cast<toka::SliceType>(s);
    if (!tSl || !sSl)
      return false;
    return preservesIndirectionWriteMonotonicity(
        tSl->ElementType, sSl->ElementType, /*behindIndirection=*/true);
  }

  if (t->isArray() || s->isArray()) {
    auto tArr = std::dynamic_pointer_cast<toka::ArrayType>(t);
    auto sArr = std::dynamic_pointer_cast<toka::ArrayType>(s);
    if (!tArr || !sArr || tArr->Size != sArr->Size ||
        tArr->SymbolicSize != sArr->SymbolicSize)
      return false;
    return preservesIndirectionWriteMonotonicity(
        tArr->ElementType, sArr->ElementType, /*behindIndirection=*/true);
  }

  if (t->typeKind == toka::Type::Primitive &&
      s->typeKind == toka::Type::Primitive) {
    if (t->getSoulName() == s->getSoulName())
      return true;
    if (behindIndirection)
      return false;
    auto primT = std::dynamic_pointer_cast<toka::PrimitiveType>(t);
    auto primS = std::dynamic_pointer_cast<toka::PrimitiveType>(s);
    if (primT && primS) {
      if (primT->isInteger() && primS->isInteger()) {
        int sW = numericTypeBitWidth(primS->Name);
        int tW = numericTypeBitWidth(primT->Name);
        return sW > 0 && tW > 0 && tW > sW &&
               (!primS->isSignedInteger() || primT->isSignedInteger());
      }
      if (primT->isFloatingPoint() && primS->isFloatingPoint()) {
        int sW = numericTypeBitWidth(primS->Name);
        int tW = numericTypeBitWidth(primT->Name);
        return sW > 0 && tW > 0 && tW > sW;
      }
    }
    return false;
  }

  if ((t->isFunction() || t->isDynFn()) && s->isShape() &&
      s->getSoulName().rfind("__Closure_", 0) == 0) {
    if (behindIndirection)
      return false;
    if (t->isFunction()) {
      auto it = ShapeMap.find(s->getSoulName());
      if (it == ShapeMap.end() || !it->second || !it->second->Members.empty())
        return false;
    }
    return true;
  }

  if (isAnonymousRecord(t) && isAnonymousRecord(s)) {
    auto tIt = ShapeMap.find(t->getSoulName());
    auto sIt = ShapeMap.find(s->getSoulName());
    if (tIt == ShapeMap.end() || sIt == ShapeMap.end() || !tIt->second ||
        !sIt->second ||
        tIt->second->Members.size() != sIt->second->Members.size())
      return false;
    for (size_t i = 0; i < tIt->second->Members.size(); ++i) {
      if (tIt->second->Members[i].Name != sIt->second->Members[i].Name)
        return false;
      if (!preservesIndirectionWriteMonotonicity(
              Sema::getPhysicalType(tIt->second->Members[i]),
              Sema::getPhysicalType(sIt->second->Members[i]),
              /*behindIndirection=*/true))
        return false;
    }
    return true;
  }

  if (t->isFunction() || t->isDynFn() || s->isFunction() || s->isDynFn()) {
    if (t->typeKind != s->typeKind)
      return false;
    if (behindIndirection) {
      auto cleanT = t->withAttributes(false, false, false);
      auto cleanS = s->withAttributes(false, false, false);
      return cleanT && cleanS && cleanT->equals(*cleanS);
    }
    if (t->isFunction()) {
      auto tf = std::static_pointer_cast<toka::FunctionType>(t);
      auto sf = std::static_pointer_cast<toka::FunctionType>(s);
      if (tf->ParamTypes.size() != sf->ParamTypes.size() ||
          tf->IsVariadic != sf->IsVariadic ||
          static_cast<int>(sf->ReceiverMode) >
              static_cast<int>(tf->ReceiverMode))
        return false;
      if (!preservesIndirectionWriteMonotonicity(tf->ReturnType, sf->ReturnType,
                                                 false))
        return false;
      for (size_t i = 0; i < tf->ParamTypes.size(); ++i) {
        if (!preservesIndirectionWriteMonotonicity(
                tf->ParamTypes[i], sf->ParamTypes[i],
                /*behindIndirection=*/true))
          return false;
      }
    } else {
      auto td = std::static_pointer_cast<toka::DynFnType>(t);
      auto sd = std::static_pointer_cast<toka::DynFnType>(s);
      if (td->ParamTypes.size() != sd->ParamTypes.size() ||
          static_cast<int>(sd->ReceiverMode) >
              static_cast<int>(td->ReceiverMode))
        return false;
      if (!preservesIndirectionWriteMonotonicity(td->ReturnType, sd->ReturnType,
                                                 false))
        return false;
      for (size_t i = 0; i < td->ParamTypes.size(); ++i) {
        if (!preservesIndirectionWriteMonotonicity(
                td->ParamTypes[i], sd->ParamTypes[i],
                /*behindIndirection=*/true))
          return false;
      }
    }
    return true;
  }

  if (t->typeKind != s->typeKind)
    return false;
  if (std::dynamic_pointer_cast<toka::ShapeType>(t) ||
      std::dynamic_pointer_cast<toka::ShapeType>(s)) {
    auto cleanT = t->withAttributes(false, false, false);
    auto cleanS = s->withAttributes(false, false, false);
    return cleanT && cleanS && cleanT->equals(*cleanS);
  }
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
  return inner && (inner->isShape() || inner->typeKind == Type::Primitive) &&
         ImplMap.count(inner->getSoulName() + "@" + ref.Declaration->Name);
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
    resolved.Bindings.back().Value = Type::fromSyntax(bound);
  }
  return result;
}

std::string Sema::resolveType(const std::string &Type, bool force) {
  // This is a legacy/source-less entry point.  All semantic alias and
  // projection resolution happens in the object overload below.
  auto typeObj = toka::Type::fromString(Type);
  return resolveType(typeObj, force)->toString();
}

std::shared_ptr<toka::Type> Sema::resolveType(std::shared_ptr<toka::Type> type,
                                              bool force) {
  if (!type)
    return nullptr;

  std::string fnId = CurrentFunction ? (!CurrentFunction->CodegenName.empty() ? CurrentFunction->CodegenName : CurrentFunction->Name) : "";
  SyntaxOrigin origin = (CurrentModule && CurrentModule->IsInterface) ? SyntaxOrigin::TKIImport : SyntaxOrigin::Generated;
  recordHandleGrammarAudit(type, origin, {FormationPhase::IntermediateLowering},
                           "", "", "", SourceLocation(), false, fnId);

  if (auto dyn = std::dynamic_pointer_cast<DynTraitType>(type)) {
    if (auto resolved = resolveDynTraitType(dyn, false))
      return resolved;
    return type;
  }

  if (auto ptr = std::dynamic_pointer_cast<toka::PointerType>(type)) {
    auto inner = resolveType(ptr->getPointeeType(), false);
    if (inner != ptr->getPointeeType()) {
      auto newPtr = std::dynamic_pointer_cast<toka::PointerType>(
          ptr->withAttributes(ptr->IsWritable, ptr->IsNullable,
                              ptr->IsBlocked));
      newPtr->PointeeType = inner;
      return newPtr;
    }
  }

  if (auto arr = std::dynamic_pointer_cast<toka::ArrayType>(type)) {
    auto inner = resolveType(arr->ElementType, false);
    if (inner != arr->ElementType) {
      auto newArr = std::dynamic_pointer_cast<toka::ArrayType>(
          arr->withAttributes(arr->IsWritable, arr->IsNullable,
                              arr->IsBlocked));
      newArr->ElementType = inner;
      return newArr;
    }
  }

  if (auto slice = std::dynamic_pointer_cast<toka::SliceType>(type)) {
    auto inner = resolveType(slice->ElementType, false);
    if (inner != slice->ElementType) {
      auto newSlice = std::dynamic_pointer_cast<toka::SliceType>(
          slice->withAttributes(slice->IsWritable, slice->IsNullable,
                                slice->IsBlocked));
      newSlice->ElementType = inner;
      return newSlice;
    }
  }

  if (auto uninit = std::dynamic_pointer_cast<toka::UninitType>(type)) {
    auto inner = resolveType(uninit->InnerType, false);
    if (inner != uninit->InnerType) {
      auto newUninit = std::dynamic_pointer_cast<toka::UninitType>(
          uninit->withAttributes(uninit->IsWritable, uninit->IsNullable,
                                 uninit->IsBlocked));
      newUninit->InnerType = inner;
      return newUninit;
    }
  }

  if (auto outcome =
          std::dynamic_pointer_cast<toka::MissOutcomeType>(type)) {
    auto payload = resolveType(outcome->PayloadType, false);
    if (payload != outcome->PayloadType) {
      auto resolved = std::dynamic_pointer_cast<toka::MissOutcomeType>(
          outcome->withAttributes(outcome->IsWritable,
                                  outcome->IsNullable,
                                  outcome->IsBlocked));
      resolved->PayloadType = payload;
      return resolved;
    }
  }

  if (auto place =
          std::dynamic_pointer_cast<toka::PlaceOutcomeType>(type)) {
    auto item = resolveType(place->ItemType, false);
    if (item != place->ItemType) {
      auto resolved = std::dynamic_pointer_cast<toka::PlaceOutcomeType>(
          place->withAttributes(place->IsWritable, place->IsNullable,
                                place->IsBlocked));
      resolved->ItemType = item;
      return resolved;
    }
  }

  if (auto fnTy = std::dynamic_pointer_cast<toka::FunctionType>(type)) {
    bool changed = false;
    std::vector<std::shared_ptr<toka::Type>> newParams;
    for (auto &p : fnTy->ParamTypes) {
      auto resolved = resolveType(p, false);
      newParams.push_back(resolved);
      if (resolved != p) changed = true;
    }
    
    auto newRet = resolveType(fnTy->ReturnType, false);
    if (newRet != fnTy->ReturnType) changed = true;
    
    if (changed) {
      auto newFn = std::dynamic_pointer_cast<toka::FunctionType>(
          fnTy->withAttributes(fnTy->IsWritable, fnTy->IsNullable,
                               fnTy->IsBlocked));
      newFn->ParamTypes = std::move(newParams);
      newFn->ReturnType = newRet;
      return newFn;
    }
  }

  if (auto fnTy = std::dynamic_pointer_cast<toka::DynFnType>(type)) {
    bool changed = false;
    std::vector<std::shared_ptr<toka::Type>> newParams;
    for (auto &parameter : fnTy->ParamTypes) {
      auto resolved = resolveType(parameter, false);
      newParams.push_back(resolved);
      if (resolved != parameter)
        changed = true;
    }
    auto newRet = resolveType(fnTy->ReturnType, false);
    if (newRet != fnTy->ReturnType)
      changed = true;
    if (changed) {
      auto newFn = std::dynamic_pointer_cast<toka::DynFnType>(
          fnTy->withAttributes(fnTy->IsWritable, fnTy->IsNullable,
                               fnTy->IsBlocked));
      newFn->ParamTypes = std::move(newParams);
      newFn->ReturnType = newRet;
      return newFn;
    }
  }

  if (auto shape = std::dynamic_pointer_cast<toka::ShapeType>(type)) {
    // A resolved shape carries its declaration identity across call and TKI
    // boundaries. Rebinding it by the caller's bare lexical name would turn
    // two module-local shapes with the same spelling into one type.
    if (shape->Decl && shape->GenericArgs.empty())
      return shape;

    auto associatedProjection =
        resolveAssociatedTypeProjection(shape->SourceSyntax, force);
    if (associatedProjection) {
      return resolveType(
          associatedProjection->withAttributes(type->IsWritable,
                                                type->IsNullable,
                                                type->IsBlocked),
          force);
    }

    if (ShapeImportMap.count(shape->Name)) {
      const_cast<ImportDecl*>(ShapeImportMap[shape->Name])->HasBeenUsed = true;
    }
    if (!shape->Name.empty() && shape->Name.front() == '(' && shape->Name.back() == ')') {
      std::string nameStr = shape->Name;
      auto finishRecord = [&](std::vector<ShapeMember> members) {
        const std::string semanticKey =
            anonymousRecordSemanticKey(members);
        std::shared_ptr<toka::Type> resolvedShapeType;
        auto cached = ParenthesizedRecordTypeCache.find(semanticKey);
        if (cached != ParenthesizedRecordTypeCache.end()) {
          resolvedShapeType = cached->second;
        } else {
          std::string UniqueName =
              "__Toka_Anon_Rec_" + std::to_string(AnonRecordCounter++);
          auto SyntheticShape = std::make_unique<ShapeDecl>(
              false, UniqueName, std::vector<GenericParam>{},
              ShapeKind::Struct, std::move(members));
          SyntheticShape->IsCompilerSynthesized = true;
          ShapeMap[UniqueName] = SyntheticShape.get();
          SyntheticShapes.push_back(std::move(SyntheticShape));

          auto concreteShapeType = std::make_shared<ShapeType>(UniqueName);
          concreteShapeType->resolve(ShapeMap[UniqueName]);
          resolvedShapeType = concreteShapeType;
          ParenthesizedRecordTypeCache.emplace(semanticKey,
                                                resolvedShapeType);
        }

        // Raw source spelling is retained only as a CodeGen compatibility
        // alias.  If one spelling denotes two semantic records, fail closed
        // instead of allowing the most recent instantiation to win.
        auto rawAlias = ParenthesizedRecordTypes.find(nameStr);
        if (rawAlias == ParenthesizedRecordTypes.end()) {
          ParenthesizedRecordTypes.emplace(nameStr, resolvedShapeType);
        } else if (rawAlias->second &&
                   rawAlias->second != resolvedShapeType) {
          rawAlias->second.reset();
        }

        return resolvedShapeType->withAttributes(
            type->IsWritable, type->IsNullable, type->IsBlocked);
      };

      if (shape->SourceSyntax &&
          shape->SourceSyntax->NodeKind == TypeSyntax::Kind::AnonymousRecord) {
        std::vector<ShapeMember> members;
        members.reserve(shape->SourceSyntax->Fields.size());
        for (const auto &field : shape->SourceSyntax->Fields) {
          ShapeMember member;
          member.Loc = field.Begin;
          member.Name = field.Name;
          member.TypeSyntax = field.Type;
          member.Type = field.Type ? field.Type->toCanonicalString() : "unknown";
          member.ResolvedType = resolveType(toka::Type::fromSyntax(field.Type),
                                            force);
          populateAnonymousRecordMember(member);
          members.push_back(std::move(member));
        }
        return finishRecord(std::move(members));
      }

      std::string inner = nameStr.substr(1, nameStr.size() - 2);
      std::vector<ShapeMember> members;
      int balance = 0;
      size_t start = 0;
      for (size_t i = 0; i < inner.size(); ++i) {
        if (inner[i] == '<' || inner[i] == '(' || inner[i] == '[') {
          balance++;
        } else if (inner[i] == '>' || inner[i] == ')' || inner[i] == ']') {
          balance--;
        } else if (inner[i] == ',' && balance == 0) {
          std::string field = inner.substr(start, i - start);
          size_t f = field.find_first_not_of(" \t\r\n");
          size_t l = field.find_last_not_of(" \t\r\n");
          if (f != std::string::npos) {
            field = field.substr(f, l - f + 1);
            if (!field.empty()) {
              size_t colon = field.find(':');
              if (colon != std::string::npos) {
                std::string fieldName = field.substr(0, colon);
                std::string fieldType = field.substr(colon + 1);
                size_t fn_f = fieldName.find_first_not_of(" \t\r\n");
                size_t fn_l = fieldName.find_last_not_of(" \t\r\n");
                if (fn_f != std::string::npos) fieldName = fieldName.substr(fn_f, fn_l - fn_f + 1);
                size_t ft_f = fieldType.find_first_not_of(" \t\r\n");
                size_t ft_l = fieldType.find_last_not_of(" \t\r\n");
                if (ft_f != std::string::npos) fieldType = fieldType.substr(ft_f, ft_l - ft_f + 1);
                
                ShapeMember sm;
                sm.Name = fieldName;
                sm.Type = fieldType;
                sm.ResolvedType = resolveType(toka::Type::fromString(fieldType), force);
                populateAnonymousRecordMember(sm);
                members.push_back(sm);
              }
            }
          }
          start = i + 1;
        }
      }
      if (start < inner.size()) {
        std::string field = inner.substr(start);
        size_t f = field.find_first_not_of(" \t\r\n");
        size_t l = field.find_last_not_of(" \t\r\n");
        if (f != std::string::npos) {
          field = field.substr(f, l - f + 1);
          if (!field.empty()) {
            size_t colon = field.find(':');
            if (colon != std::string::npos) {
              std::string fieldName = field.substr(0, colon);
              std::string fieldType = field.substr(colon + 1);
              size_t fn_f = fieldName.find_first_not_of(" \t\r\n");
              size_t fn_l = fieldName.find_last_not_of(" \t\r\n");
              if (fn_f != std::string::npos) fieldName = fieldName.substr(fn_f, fn_l - fn_f + 1);
              size_t ft_f = fieldType.find_first_not_of(" \t\r\n");
              size_t ft_l = fieldType.find_last_not_of(" \t\r\n");
              if (ft_f != std::string::npos) fieldType = fieldType.substr(ft_f, ft_l - ft_f + 1);
              
              ShapeMember sm;
              sm.Name = fieldName;
              sm.Type = fieldType;
              sm.ResolvedType = resolveType(toka::Type::fromString(fieldType), force);
              populateAnonymousRecordMember(sm);
              members.push_back(sm);
            }
          }
        }
      }

      return finishRecord(std::move(members));
    }

    // [NEW] Local Scope Alias Lookup (for T -> i32)
    if (CurrentScope && !shape->Decl && !shape->BypassesCurrentTypeAlias) {
      SymbolInfo *Sym = nullptr;
      if (CurrentScope->findSymbol(shape->Name, Sym)) {
        if (Sym && Sym->IsTypeAlias && Sym->TypeObj) {
          // Generic substitution must be capture-avoiding.  Given an outer
          // T and an inner generic instantiated as Inner<&T>, the inner
          // scope contains T := &T.  Resolving the free T inside that target
          // against the same mapping would expand forever (&T -> &&T -> ...).
          // Treat a re-entry as the still-free outer type name; a surrounding
          // substitution scope may resolve it later.
          if (!m_ResolvingTypeAliasSymbols.insert(Sym->SymbolID).second) {
            shape->BypassesCurrentTypeAlias = true;
            return type;
          }
          // We found T -> i32 (TypeObj).
          auto resolved = resolveType(Sym->TypeObj, force);
          m_ResolvingTypeAliasSymbols.erase(Sym->SymbolID);
          if (!resolved)
            return type;
          auto attributed = resolved->withAttributes(
              resolved->IsWritable || type->IsWritable,
              resolved->IsNullable || type->IsNullable,
              resolved->IsBlocked || type->IsBlocked);
          attributed->IsCede = attributed->IsCede || type->IsCede;
          return attributed;
        }
      }
    }

    // [FIX] Check for Aliases (including Generic Aliases) BEFORE finding
    // Shape Template
    if (!shape->Decl && TypeAliasMap.count(shape->Name)) {
      const auto &aliasInfo = TypeAliasMap[shape->Name];
      if (!shape->GenericArgs.empty() && !aliasInfo.GenericParams.empty()) {
        for (auto &Arg : shape->GenericArgs) {
          Arg = resolveType(Arg, force);
        }
        if (aliasInfo.GenericParams.size() == shape->GenericArgs.size()) {
          auto targetTy = instantiateAliasTarget(aliasInfo, shape->GenericArgs);

          if (aliasInfo.IsStrong && !force) {
            // Strong aliases keep an isolated nominal identity, but their
            // concrete target now arrives as a semantic Type rather than a
            // generated spelling that must be parsed again.
            targetTy = resolveType(targetTy, false);
            auto targetSh = std::dynamic_pointer_cast<ShapeType>(targetTy);
            if (targetSh && targetSh->Decl) {
              std::string mangledName = shape->Name + "_M";
              for (const auto &arg : shape->GenericArgs) {
                const std::string argName =
                    arg ? arg->getMangledName() : "unknown";
                mangledName += "_" + std::to_string(argName.size()) + "_" +
                               argName;
              }

              if (!ShapeMap.count(mangledName)) {
                auto cloned = new ShapeDecl(*targetSh->Decl);
                cloned->NominalId.reset();
                cloned->IsCompilerSynthesized = true;
                cloned->InstantiationTemplate = nullptr;
                cloned->NominalLayoutOrigin = targetSh->Decl;
                cloned->NominalLayoutSyntax = aliasInfo.TargetSyntax;
                cloned->NominalLayoutParameters = aliasInfo.GenericParams;
                cloned->InstantiationArgs.clear();
                cloned->OwnerLinkName.clear();
                cloned->Name = mangledName;
                cloned->CodegenName = mangledName;
                cloned->OwnerLinkName = mangledName;
                cloned->GenericParams.clear();
                ShapeMap[mangledName] = cloned;
                if (aliasInfo.Declaration) {
                  cloned->setVisibility(aliasInfo.Declaration->Vis);
                  auto owner = DeclarationLexicalScopes.find(aliasInfo.Declaration);
                  if (owner != DeclarationLexicalScopes.end())
                    DeclarationLexicalScopes[cloned] = owner->second;
                }
                SyntheticShapes.push_back(std::unique_ptr<ShapeDecl>(cloned));
              }

              auto newShape = std::make_shared<ShapeType>(mangledName);
              newShape->resolve(ShapeMap[mangledName]);
              return newShape->withAttributes(type->IsWritable,
                                               type->IsNullable,
                                               type->IsBlocked);
            }
            return shape;
          }
          return resolveType(targetTy, force);
        }
      }
    }

    // [NEW] Monomorphization Trigger
    if (!shape->GenericArgs.empty()) {
      static const std::set<std::string> noDeclaredParameters;
      const std::set<std::string> *declaredParameters =
          &noDeclaredParameters;
      if (CurrentFunction) {
        auto owner = DeclarationLexicalScopes.find(CurrentFunction);
        if (owner != DeclarationLexicalScopes.end() && owner->second)
          declaredParameters =
              &owner->second->GenericTypeParameterNames;
      } else if (CurrentModule) {
        ModuleScope *owner = CurrentModule->Loc.isValid()
                                 ? getLexicalModule(CurrentModule->Loc)
                                 : nullptr;
        if (owner)
          declaredParameters = &owner->GenericTypeParameterNames;
      }
      // 1. Resolve arguments first
      for (auto &Arg : shape->GenericArgs) {
        Arg = resolveType(Arg, force);
        markCallerBoundTypeLeaves(Arg, *declaredParameters);
      }
      // A type containing a caller-bound parameter is a generic expression,
      // not a monomorphization request.  Materializing Vec<&T>, for example,
      // would instantiate Vec and every impl with an unresolved T and allow
      // nested substitution scopes to capture it repeatedly.  Keep the
      // nominal template identity and defer all shape/impl instantiation until
      // the enclosing function receives concrete arguments.
      bool deferred = false;
      for (const auto &Arg : shape->GenericArgs)
        deferred = deferred || containsDeferredTypeParameter(Arg);
      if (deferred) {
        SourceLocation lookupLoc =
            CurrentFunction && CurrentFunction->Loc.isValid()
                ? CurrentFunction->Loc
                : CurrentModule ? CurrentModule->Loc : SourceLocation();
        if (ShapeDecl *decl = findVisibleShapeDecl(shape->Name, lookupLoc))
          shape->resolve(decl);
        return shape;
      }
      // 2. Instantiate
      return instantiateGenericShape(shape);
    }

    size_t scopePos = shape->Name.find("::");
    if (scopePos != std::string::npos) {
      std::string ModName = shape->Name.substr(0, scopePos);
      std::string TargetType = shape->Name.substr(scopePos + 2);
      SymbolInfo *modSpecPtr = nullptr;
      std::string actualModName = ModName;
      if (CurrentScope && CurrentScope->findVariableWithDeref(ModName, modSpecPtr, actualModName) &&
          modSpecPtr->ReferencedModule) {
        SymbolInfo modSpec = *modSpecPtr;
        modSpecPtr->HasBeenUsed = true;
        if (modSpecPtr->ImportingDecl) {
          const_cast<ImportDecl*>(modSpecPtr->ImportingDecl)->HasBeenUsed = true;
        }
        ModuleScope *target = (ModuleScope *)modSpec.ReferencedModule;
        if (target->TypeAliases.count(TargetType)) {
          auto &aliasInfo = target->TypeAliases[TargetType];
          if (!aliasInfo.IsStrong || force) {
            auto resolved = lowerAliasTarget(aliasInfo);
            return resolveType(
                resolved->withAttributes(type->IsWritable, type->IsNullable),
                force);
          }
        }
      }
    }

    if (TypeAliasMap.count(shape->Name)) {
      const auto &aliasInfo = TypeAliasMap[shape->Name];
      if (!aliasInfo.IsStrong) {
        // [Weak Alias] Transparent Synonym
        auto resolved = lowerAliasTarget(aliasInfo);
        if (auto resShape = std::dynamic_pointer_cast<ShapeType>(resolved)) {
          if (!shape->GenericArgs.empty())
            resShape->GenericArgs = shape->GenericArgs;
        }
        return resolveType(
            resolved->withAttributes(type->IsWritable, type->IsNullable,
                                     type->IsBlocked), force);
      } else {
        // [Strong Alias] Isolated Identity with Cloned Structure
        if (!force && !ShapeMap.count(shape->Name)) {
          auto targetTy = resolveType(lowerAliasTarget(aliasInfo), false);
          if (auto targetSh = std::dynamic_pointer_cast<ShapeType>(targetTy)) {
            if (targetSh->Decl) {
              auto cloned = new ShapeDecl(*targetSh->Decl);
              cloned->NominalId.reset();
              cloned->IsCompilerSynthesized = true;
              cloned->InstantiationTemplate = nullptr;
              cloned->NominalLayoutOrigin = targetSh->Decl;
              cloned->NominalLayoutSyntax = aliasInfo.TargetSyntax;
              cloned->NominalLayoutParameters = aliasInfo.GenericParams;
              cloned->InstantiationArgs.clear();
              cloned->OwnerLinkName.clear();
              cloned->Name = shape->Name;
              cloned->CodegenName = shape->Name;
              cloned->OwnerLinkName = shape->Name;
              ShapeMap[cloned->Name] = cloned;
              if (aliasInfo.Declaration) {
                cloned->setVisibility(aliasInfo.Declaration->Vis);
                auto owner = DeclarationLexicalScopes.find(aliasInfo.Declaration);
                if (owner != DeclarationLexicalScopes.end())
                  DeclarationLexicalScopes[cloned] = owner->second;
              }
              SyntheticShapes.push_back(std::unique_ptr<ShapeDecl>(cloned));
            }
          }
        }
        if (!force) {
          if (ShapeMap.count(shape->Name)) {
            shape->resolve(ShapeMap[shape->Name]);
            return shape;
          }
          return shape;
        }
        return resolveType(lowerAliasTarget(aliasInfo), true);
      }
    }

    SourceLocation lookupLoc =
        CurrentFunction && CurrentFunction->Loc.isValid()
            ? CurrentFunction->Loc
            : CurrentModule ? CurrentModule->Loc : SourceLocation();
    if (ShapeDecl *decl = findVisibleShapeDecl(shape->Name, lookupLoc))
      shape->resolve(decl);
  }

  if (auto prim = std::dynamic_pointer_cast<toka::PrimitiveType>(type)) {
    if (TypeAliasMap.count(prim->Name)) {
      const auto &info = TypeAliasMap[prim->Name];
      if (!info.IsStrong || force) {
        auto resolved = lowerAliasTarget(info);
        return resolveType(
            resolved->withAttributes(type->IsWritable, type->IsNullable),
            force);
      }
      return prim;
    }
  }

  // Primitives can also be aliased potentially? Or just shapes.
  // currently Type::fromString parses unknown as ShapeType so this covers
  // aliases.
  return type;
}

std::shared_ptr<toka::Type>
Sema::instantiateGenericShape(std::shared_ptr<ShapeType> GenericShape) {
  if (!GenericShape)
    return GenericShape;

  // 1. Find the Template
  std::string templateName = GenericShape->Name;
  ShapeDecl *Template = GenericShape->Decl;
  if (!Template) {
    Template = findVisibleShapeDecl(
        templateName,
        CurrentFunction ? CurrentFunction->Loc : SourceLocation());
  }
  if (!Template) {
    // Maybe alias logic here, but let's assume direct lookup first
    return GenericShape;
  }
  if (Template->GenericParams.empty()) {
    // Not a generic template, why args?
    // Error or ignore? Error.
    // For now, return generic shape (unresolved) or error
    return GenericShape;
  }

  if (Template->GenericParams.size() != GenericShape->GenericArgs.size()) {
    // Error: Arity mismatch
    return GenericShape;
  }

  // A generic template may contain a field such as BufferedReader<'R>.  Its
  // argument is dependent until the enclosing template is instantiated, so a
  // concrete trait-bound lookup here would incorrectly reject 'R (and leave
  // later semantic passes with a null type).  Preserve the dependent type;
  // the normal instantiation path substitutes and validates the concrete
  // argument before materializing the nested shape.
  for (const auto &arg : GenericShape->GenericArgs) {
    const std::string name = arg ? arg->toString() : "";
    if (name.find('\'') != std::string::npos)
      return GenericShape;
  }

  // [NEW] Check Trait Bounds and Morphic Exemption
  for (size_t i = 0; i < Template->GenericParams.size(); ++i) {
    auto &Param = Template->GenericParams[i];
    auto ArgType = GenericShape->GenericArgs[i];

    if (!checkMorphologyBounds(Template->Loc, Param, ArgType))
      return GenericShape;

    // All type parameters denote full legal types. Explicit morphology and
    // capability bounds above/below remain independent admission conditions.

    if (!Param.TraitBounds.empty()) {
      if (!checkTraitBounds(Template->Loc, Param.Name, Param.TraitBounds,
                            ArgType)) {
        // The diagnostic is already recorded by checkTraitBounds.  Keep a
        // non-null type here so later semantic recovery cannot dereference a
        // null resolved type before the compiler reports that failure.
        return GenericShape;
      }
    }
  }

  // Use the declaration's codegen identity as the instance family. It stays
  // equal to the source name for non-colliding templates, but declareGlobals
  // assigns a module-scoped identity when two modules declare the same name.
  std::string templateIdentity = Template->CodegenName.empty()
                                     ? Template->Name
                                     : Template->CodegenName;
  std::string cacheKey = Template->NominalId
                             ? Template->NominalId->mangled()
                             : templateIdentity;
  cacheKey += "_M";
  std::string mangledName = templateIdentity + "_M";
  for (auto &Arg : GenericShape->GenericArgs) {
    const std::string argumentIdentity = Arg->canonicalMangledName();
    cacheKey += "_" + argumentIdentity;
    mangledName += "_" + Arg->getMangledName();
  }

  // 3. Check Cache
  // We use ShapeMap as the primary cache for instantiated decls.
  // We also have a GenericShapeCache if we want to return the same ShapeType
  // object too.
  if (GenericShapeCache.count(cacheKey)) {
    auto cached = std::dynamic_pointer_cast<ShapeType>(
        GenericShapeCache[cacheKey]->withAttributes(
            GenericShape->IsWritable, GenericShape->IsNullable,
            GenericShape->IsBlocked));
    cached->IsCede = GenericShape->IsCede;
    cached->VariantSuffix = GenericShape->VariantSuffix;
    return cached;
  }

  // 4. Instantiate (Cache-First Cycle Breaking)
  // Create partial decl first to allow recursion
  auto NewDecl = std::make_unique<ShapeDecl>(
      Template->IsPub, mangledName, std::vector<GenericParam>{}, Template->Kind,
      std::vector<ShapeMember>{});
  NewDecl->setVisibility(Template->Vis);
  NewDecl->IsCompilerSynthesized = true;
  // Preserve the exact instantiated arguments even though the materialized
  // declaration uses a concrete synthetic name.  Consumers need this to
  // recover nominal element identity without reparsing that name.
  NewDecl->InstantiationTemplate = Template;
  NewDecl->InstantiationArgs = GenericShape->GenericArgs;
  NewDecl->CodegenName = mangledName;
  NewDecl->OwnerLinkName =
      Template->OwnerLinkName.empty() ? mangledName : Template->OwnerLinkName;
  if (!Template->OwnerLinkName.empty()) {
    NewDecl->OwnerLinkName += "_M";
    for (const auto &argument : GenericShape->GenericArgs) {
      const std::string encoded =
          argument ? argument->canonicalMangledName()
                   : std::string("unknown");
      NewDecl->OwnerLinkName += "_" + std::to_string(encoded.size()) + "_" +
                                encoded;
    }
  }
  NewDecl->Loc = Template->Loc;

  ShapeDecl *storedDecl = NewDecl.get();
  // Register IMMEDIATELY in Sema's primary map for resolution
  ShapeMap[mangledName] = storedDecl;
  auto templateOwner = DeclarationLexicalScopes.find(Template);
  if (templateOwner != DeclarationLexicalScopes.end())
    DeclarationLexicalScopes[storedDecl] = templateOwner->second;

  // Add to CurrentModule to ensure CodeGen visibility
  GenericInstancesModule->Shapes.push_back(std::move(NewDecl));

  auto NewShapeTy = std::make_shared<toka::ShapeType>(mangledName);
  NewShapeTy->Decl = storedDecl;
  GenericShapeCache[cacheKey] = NewShapeTy; // Cache base version

  // Preserve the source-level destructor boundary on instantiated generic
  // records.  A field-level drop mask is only sound for compiler-generated
  // structural destructors; an `@Encap drop` may enforce whole-object
  // invariants.  Generic templates are instantiated before the normal
  // non-generic shape pass, so derive this fact directly from their impl
  // templates.
  const std::string implKey = genericImplKey(Template);
  if (GenericImplMap.count(implKey)) {
    for (auto *implTemplate : GenericImplMap[implKey]) {
      if (getTraitFamilyName(implTemplate->TraitName) != "Encap")
        continue;
      for (const auto &method : implTemplate->Methods) {
        if (method->Name == "drop") {
          storedDecl->HasExplicitDrop = true;
          break;
        }
      }
      if (storedDecl->HasExplicitDrop)
        break;
    }
  }

  // Now resolve members with recursion enabled using substMap...
  // Wait, we need to return ResultTy but the members are in storedDecl.
  // storedDecl is shared by all attributes versions. Correct.
  std::vector<ShapeMember> newMembers;
  std::map<std::string, std::shared_ptr<toka::Type>> substMap;

  for (size_t i = 0; i < Template->GenericParams.size(); ++i) {
    std::string k = Template->GenericParams[i].Name;
    substMap[k] = GenericShape->GenericArgs[i];
    if (!k.empty() && k[0] == '\'') substMap[k.substr(1)] = GenericShape->GenericArgs[i];
  }

  for (auto &oldMember : Template->Members) {
    ShapeMember newM = oldMember;

    newM.Type = oldMember.Type; // Wait, actually resolveMember parses `m.Type` and we substitute there! We don't need any pre-computation here.
    newMembers.push_back(std::move(newM));
  }

  // Update members of the already-registered decl
  storedDecl->Members = std::move(newMembers);

  // Recursively analyze the new shape (resolve members fully)
  // We manually run the resolution logic that analyzeShapes does
  for (auto &member : storedDecl->Members) {
    auto resolveMember = [&](ShapeMember &m) {
      if (m.ResolvedType)
        return;

      // [NEW] Structural Substitution.  The declaration's TypeSyntax is
      // lowered directly; generic substitution then works on semantic Type
      // rather than reparsing a synthesized spelling.
      auto memberTypeObj = Sema::synthesizePhysicalTypeObject(
          m, &m == &member);
      auto subObj = memberTypeObj->substitute(substMap);
      if (m.Permission.HandleLayers.empty() &&
          m.Permission.Morphology == BindingMorphology::None && m.TypeSyntax &&
          m.TypeSyntax->NodeKind == TypeSyntax::Kind::Named) {
        auto actual = substMap.find(m.TypeSyntax->Text);
        if (actual != substMap.end() &&
            std::dynamic_pointer_cast<toka::PointerType>(actual->second)) {
          // Store the complete argument type; declaration permissions govern access.
          subObj = actual->second;
        }
      }
      std::string newStr = subObj->toString();

      // Update m.Type to ensure downstream logic (e.g. CodeGen) perceives the substituted template type
      m.Type = newStr;

      // Reparse the substituted spelling before resolving it.  `subObj` can
      // still carry a symbolic array extent from the template (for example
      // `[u8; N_]` in `bytes_from_array<N_>`), whereas `fullTypeStr` has the
      // concrete extent.  Resolve the resulting Type object rather than
      // retaining only a string so imported shapes keep their declaration
      // identity even when modules export the same short name.
      m.ResolvedType = resolveType(subObj);
      if (m.ResolvedType) {
        std::string genericArgsStr = "<";
        for (size_t gi = 0; gi < GenericShape->GenericArgs.size(); ++gi) {
          if (gi > 0) genericArgsStr += ", ";
          genericArgsStr += GenericShape->GenericArgs[gi] ? GenericShape->GenericArgs[gi]->toString() : "unknown";
        }
        genericArgsStr += ">";
        recordHandleGrammarAudit(m.ResolvedType, SyntaxOrigin::SourceSurface,
                                 {FormationPhase::GenericInstance},
                                 templateName, genericArgsStr, m.Name, m.Loc);
      }
    };

    // [NEW] Handle Nested Substitution for SubMembers (Variants)
    for (auto &sub : member.SubMembers) {
      resolveMember(sub);
    }

    if (!(storedDecl->Kind == ShapeKind::Enum && member.IsUnitVariant))
      resolveMember(member);
  }

  if (hasUnboxedValueCycle(storedDecl)) {
    m_UnboxedCycleDeclarations.insert(storedDecl);
    error(Template, DiagID::ERR_RECURSIVE_VALUE_LAYOUT, mangledName);
  }

  auto instance = std::make_shared<ShapeType>(mangledName);
  instance->resolve(storedDecl);

  // [Legacy] Late validation for generic bare union instantiation.
  // Parser rejects new bare union syntax, but imported/older IR may still need
  // the latent blacklist check after generic substitution.
  if (storedDecl->Kind == ShapeKind::Union) {
    for (const auto &memb : storedDecl->Members) {
      if (!memb.ResolvedType)
        continue;

      // 1. Check for Forbidden Primitive Types (bool, strict enum)
      auto underlying = getDeepestUnderlyingType(memb.ResolvedType);
      bool invalid = false;
      std::string reason = "";

      if (underlying->isBoolean()) {
        invalid = true;
        reason = "bool";
      } else if (auto st =
                     std::dynamic_pointer_cast<toka::ShapeType>(underlying)) {
        // Naive Check for Strict Enum (without full ShapeMap lookup if easy)
        // We can access ShapeMap from Sema
        if (ShapeMap.count(st->Name)) {
          ShapeDecl *SD = ShapeMap[st->Name];
          if (SD->Kind == ShapeKind::Enum) {
            invalid = true;
            reason = "strict enum";
          }
        }
      }

      if (invalid) {
        DiagnosticEngine::report(getLoc(storedDecl),
                                 DiagID::ERR_UNION_INVALID_MEMBER, memb.Name,
                                 memb.Type, reason);
        HasError = true;
      }

      // 2. Check for Pointer Morphology (&^~*)
      bool isPointer = false;
      if (memb.IsUnique || memb.IsShared || memb.IsRawPointer ||
          memb.IsReference || memb.ResolvedType->isPointer()) {
        isPointer = true;
      }

      if (isPointer) {
        DiagnosticEngine::report(getLoc(storedDecl),
                                 DiagID::ERR_UNION_RESOURCE_TYPE, memb.Name,
                                 memb.Type);
        DiagnosticEngine::report(getLoc(storedDecl),
                                 DiagID::NOTE_UNION_RESOURCE_TIP, memb.Type);
        HasError = true;
      }
    }
  }

  // [NEW] Synchronous Impl Instantiation
  // If this shape has generic impls, instantiate them all now so that
  // m_ShapeProps (HasDrop) and MethodMap are populated before sovereignty
  // checks.
  // [FIX] Moved here to ensure storedDecl->Members is populated first.
  std::set<ImplDecl*> instantiatedImpls;
  auto instantiateMatchingImpls = [&](const std::string &k) {
    if (GenericImplMap.count(k)) {
      for (auto *ImplTemplate : GenericImplMap[k]) {
        if (instantiatedImpls.insert(ImplTemplate).second) {
          instantiateGenericImpl(ImplTemplate, mangledName,
                                 GenericShape->GenericArgs, storedDecl);
        }
      }
    }
  };
  instantiateMatchingImpls(implKey);
  if (implKey != Template->Name) instantiateMatchingImpls(Template->Name);
  if (!Template->CodegenName.empty() && implKey != Template->CodegenName)
    instantiateMatchingImpls(Template->CodegenName);
  std::string implSuffix = "::" + Template->Name;
  for (const auto &pair : GenericImplMap) {
    if (pair.first.length() >= implSuffix.length() &&
        pair.first.compare(pair.first.length() - implSuffix.length(), implSuffix.length(), implSuffix) == 0) {
      for (auto *ImplTemplate : pair.second) {
        if (instantiatedImpls.insert(ImplTemplate).second) {
          instantiateGenericImpl(ImplTemplate, mangledName,
                                 GenericShape->GenericArgs, storedDecl);
        }
      }
    }
  }
  Slice4CopyProofs.erase(storedDecl);
  CopyProofMap.erase(canonicalTypeFactKey(storedDecl->Name, storedDecl->Loc));
  validateSlice4CopyAndDup(*GenericInstancesModule);
  auto result = std::dynamic_pointer_cast<ShapeType>(
      NewShapeTy->withAttributes(GenericShape->IsWritable,
                                 GenericShape->IsNullable,
                                 GenericShape->IsBlocked));
  result->IsCede = GenericShape->IsCede;
  result->VariantSuffix = GenericShape->VariantSuffix;
  return result;
}

bool Sema::isTypeCompatible(std::shared_ptr<toka::Type> Target,
                            std::shared_ptr<toka::Type> Source) {
  if (!Target || !Source)
    return false;

  if (Target->isUnknown() || Source->isUnknown())
    return true;

  if (Source->isNever())
    return true;
  if (Target->isNever())
    return Source->isNever();

  // [CORE] Strong Type Wall: Strict Name Identity (Shapes only)
  bool isTShape =
      Target->isShape() || (Target->isPointer() && Target->getPointeeType() &&
                            Target->getPointeeType()->isShape());
  bool isSShape =
      Source->isShape() || (Source->isPointer() && Source->getPointeeType() &&
                            Source->getPointeeType()->isShape());

  if (isTShape && isSShape) {
    std::string tName = toka::Type::stripMorphology(Target->getSoulName());
    std::string sName = toka::Type::stripMorphology(Source->getSoulName());

    if (TypeAliasMap.count(tName) && TypeAliasMap[tName].IsStrong) {
      if (tName != sName) {
        return false;
      }
    }
    if (TypeAliasMap.count(sName) && TypeAliasMap[sName].IsStrong) {
      if (tName != sName) {
        // <<
        // "\n";
        return false;
      }
    }
  }

  // [NEW] Canonicalize types before comparison
  auto T = resolveType(Target, false);
  auto S = resolveType(Source, false);

  bool isTAnon = isAnonymousRecord(T);
  bool isSAnon = isAnonymousRecord(S);

  if (isTAnon || isSAnon) {
    if (isTAnon && isSAnon) {
      // Rule 1: Both are Anon, structural check (bidirectional/order-equal compatibility)
      std::string tName = T->getSoulName();
      std::string sName = S->getSoulName();
      return areStructsStructurallyCompatible(this, tName, sName);
    }
    if (!isTAnon && isSAnon) {
      // Rule 2: Nominal Target, Anon Source: single-direction coercion
      if (T->isShape()) {
        std::string tName = T->getSoulName();
        std::string sName = S->getSoulName();
        return areStructsStructurallyCompatible(this, tName, sName);
      }
      return false;
    }
    // Rule 3: Anon Target, Nominal Source: ALWAYS FALSE
    return false;
  }

  auto resolvedShapeDecl = [](const std::shared_ptr<toka::Type> &type) {
    if (!type)
      return static_cast<ShapeDecl *>(nullptr);
    auto shape = std::dynamic_pointer_cast<ShapeType>(type->getSoulType());
    return shape ? shape->Decl : nullptr;
  };
  ShapeDecl *targetDecl = resolvedShapeDecl(T);
  ShapeDecl *sourceDecl = resolvedShapeDecl(S);
  if (targetDecl && sourceDecl) {
    const bool sameNominal =
        targetDecl->NominalId && sourceDecl->NominalId &&
        *targetDecl->NominalId == *sourceDecl->NominalId;
    if (targetDecl != sourceDecl && !sameNominal && !T->equals(*S))
      return false;
  }

  // Identity: For strong aliases, this is the final authority.
  if (T->equals(*S))
    return true;

  // [Fix] Value Compatibility: T# is compatible with T (and vice versa) for
  // non-indirection types.
  if (T->typeKind == S->typeKind && T->typeKind == Type::Primitive) {
    if (T->getSoulName() == S->getSoulName())
      return true;
  }

  // Check if one resolved to the other (Weak alias resolution check)
  // If T is a weak alias, resolveType(T, true) will get its target.
  // But wait, resolveType(Target, false) already resolves weak aliases.
  // We only need additional structural checks for non-alias types.

  // [NEW] FunctionType/DynFnType and Closure Compatibility
  if ((T->typeKind == toka::Type::Function || T->typeKind == toka::Type::DynFn) && S->typeKind == toka::Type::Shape) {
    bool isDynFn = T->typeKind == toka::Type::DynFn;
    std::vector<std::shared_ptr<Type>> paramTypes;
    std::shared_ptr<Type> returnType;
    
    if (isDynFn) {
        auto tFn = std::static_pointer_cast<toka::DynFnType>(T);
        paramTypes = tFn->ParamTypes;
        returnType = tFn->ReturnType;
    } else {
        auto tFn = std::static_pointer_cast<toka::FunctionType>(T);
        paramTypes = tFn->ParamTypes;
        returnType = tFn->ReturnType;
    }
    
    auto sSh = std::static_pointer_cast<toka::ShapeType>(S);
    if (sSh->Name.find("__Closure_") == 0) {
      if (MethodDecls.count(sSh->Name) && MethodDecls[sSh->Name].count("call")) {
        auto *invokeFn = MethodDecls[sSh->Name]["call"];
        CallableReceiverMode targetMode = getCallableReceiverMode(*T);
        CallableReceiverMode closureMode = invokeFn->ClosureReceiver;
        if (static_cast<int>(targetMode) < static_cast<int>(closureMode))
          return false;
        if (paramTypes.size() == invokeFn->Args.size() - 1) {
          bool ok = true;
          for (size_t i = 0; i < paramTypes.size(); ++i) {
            auto expectedArg = paramTypes[i];
            auto actualArg = resolveType(
                invokeFn->Args[i + 1].ResolvedType
                    ? invokeFn->Args[i + 1].ResolvedType
                    : synthesizePhysicalTypeObject(invokeFn->Args[i + 1]),
                false);
            if (!isTypeCompatible(expectedArg, actualArg)) {
              ok = false;
              break;
            }
          }
          if (ok) {
            auto sRet = resolveType(
                invokeFn->ResolvedReturnType
                    ? invokeFn->ResolvedReturnType
                    : invokeFn->ReturnTypeSyntax
                          ? toka::Type::fromSyntax(invokeFn->ReturnTypeSyntax)
                          : toka::Type::fromString(invokeFn->ReturnType),
                false);
            if (isTypeCompatible(returnType, sRet)) {
              return true;
            }
          }
        }
      }
    }
  }

  if (T->typeKind == S->typeKind &&
      (T->typeKind == toka::Type::Function ||
       T->typeKind == toka::Type::DynFn)) {
    std::vector<std::shared_ptr<Type>> targetParams;
    std::vector<std::shared_ptr<Type>> sourceParams;
    std::shared_ptr<Type> targetReturn;
    std::shared_ptr<Type> sourceReturn;
    if (T->typeKind == toka::Type::Function) {
      auto targetFn = std::static_pointer_cast<FunctionType>(T);
      auto sourceFn = std::static_pointer_cast<FunctionType>(S);
      targetParams = targetFn->ParamTypes;
      sourceParams = sourceFn->ParamTypes;
      targetReturn = targetFn->ReturnType;
      sourceReturn = sourceFn->ReturnType;
    } else {
      auto targetFn = std::static_pointer_cast<DynFnType>(T);
      auto sourceFn = std::static_pointer_cast<DynFnType>(S);
      targetParams = targetFn->ParamTypes;
      sourceParams = sourceFn->ParamTypes;
      targetReturn = targetFn->ReturnType;
      sourceReturn = sourceFn->ReturnType;
    }
    if (static_cast<int>(getCallableReceiverMode(*S)) <=
            static_cast<int>(getCallableReceiverMode(*T)) &&
        targetParams.size() == sourceParams.size()) {
      bool compatible = isTypeCompatible(targetReturn, sourceReturn);
      for (size_t i = 0; compatible && i < targetParams.size(); ++i)
        compatible = isTypeCompatible(targetParams[i], sourceParams[i]);
      if (compatible)
        return true;
    }
  }

  if (auto *dyn = dynamic_cast<DynTraitType *>(T.get()))
    return hasOrdinaryDynImpl(*dyn, S);

  auto primT = std::dynamic_pointer_cast<toka::PrimitiveType>(T);
  auto primS = std::dynamic_pointer_cast<toka::PrimitiveType>(S);
  if (primT && primS) {
    if (primT->isInteger() && primS->isInteger()) {
      int sW = numericTypeBitWidth(primS->Name);
      int tW = numericTypeBitWidth(primT->Name);
      bool sSigned = primS->isSignedInteger();
      bool tSigned = primT->isSignedInteger();

      if (sW > 0 && tW > 0) {
        // Safe implicit widening conditions:
        // 1. Target width must be strictly larger than Source width (equal width relies on identical Type matching earlier)
        // 2. Cannot cast from Signed to Unsigned implicitly (since negative values wrap to huge positive values)
        if (tW > sW && (!sSigned || tSigned)) {
          return true;
        }
      }
    }
    
    if (primT->isFloatingPoint() && primS->isFloatingPoint()) {
      int sW = numericTypeBitWidth(primS->Name);
      int tW = numericTypeBitWidth(primT->Name);
      if (sW > 0 && tW > 0 && tW > sW) {
        return true; 
      }
    }

  }

  // String literal (str) to pointer (*char) decay
  if (primS && primS->Name == "str") {
    // T could be *i8 or *u8 or *char
    if (auto ptr = std::dynamic_pointer_cast<toka::PointerType>(T)) {
      if (auto pte = std::dynamic_pointer_cast<toka::PrimitiveType>(
              ptr->getPointeeType())) {
        if (pte->Name == "i8" || pte->Name == "u8" || pte->Name == "char")
          return true;
      }
    }
  }

  // cstr shape to pointer decay (FFI zero-friction)
  if (Source->isShape() && Source->getSoulName() == "cstr") {
    if (auto ptr = std::dynamic_pointer_cast<toka::PointerType>(T)) {
      if (auto pte = std::dynamic_pointer_cast<toka::PrimitiveType>(
              ptr->getPointeeType())) {
        if (pte->Name == "i8" || pte->Name == "u8" || pte->Name == "char")
          return true;
      }
    }
  }

  // 0. [Toka 1.3] Morphology-Based Permission Decay & Nullability Covariance
  // "ReadOnly Target is compatible with Writable Source of same morphology."
  // "Nullable Target is compatible with Non-Nullable Source of same
  // morphology."
  bool bothPointers = Target->isPointer() && Source->isPointer();
  if (bothPointers) {
    auto targetPtr = std::dynamic_pointer_cast<toka::PointerType>(Target);
    auto sourcePtr = std::dynamic_pointer_cast<toka::PointerType>(Source);

    // Rule 1: Morphologies MUST match exactly in Toka 1.3
    if (targetPtr->typeKind == sourcePtr->typeKind) {
      if (targetPtr->typeKind != toka::Type::RawPtr &&
          (targetPtr->IsNullable || sourcePtr->IsNullable))
        return false;
      auto tInner = targetPtr->getPointeeType();
      auto sInner = sourcePtr->getPointeeType();
      while (tInner && sInner &&
             (tInner->isPointer() || tInner->isReference()) &&
             (sInner->isPointer() || sInner->isReference())) {
        if (tInner->typeKind != sInner->typeKind ||
            tInner->IsNullable != sInner->IsNullable ||
            (tInner->IsWritable && !sInner->IsWritable)) {
          return false;
        }
        tInner = tInner->getPointeeType();
        sInner = sInner->getPointeeType();
      }
      // Rule 2: Pointee Types must be compatible
      if (isTypeCompatible(targetPtr->getPointeeType(),
                           sourcePtr->getPointeeType())) {
        // Rule 3: Permission Decay (Source Writable -> Target ReadOnly)
        bool permissionMatch =
            (sourcePtr->IsWritable || !targetPtr->IsWritable);
        bool nullabilityMatch =
            (targetPtr->IsNullable || !sourcePtr->IsNullable);

        if (permissionMatch && nullabilityMatch)
          return true;
      }
    }
  }


  // 1. Array to Pointer Decay (e.g. [10]i32 -> *i32)
  if (auto ptrT = std::dynamic_pointer_cast<toka::PointerType>(T)) {
    if (auto arrS = std::dynamic_pointer_cast<toka::ArrayType>(S)) {
      if (ptrT->getPointeeType()->isCompatibleWith(
              *arrS->getArrayElementType())) {
        return true;
      }
    }
  }

  // 3. Implicit Dereference (Reference -> Value)
  // If Source is Reference (&T) and Target is Value (T), allow if T is
  // compatible. Non-cede parameters observe the referenced soul without
  // transferring ownership.
  if (auto refS = std::dynamic_pointer_cast<toka::ReferenceType>(S)) {
    // Check if Target is NOT a reference
    if (!std::dynamic_pointer_cast<toka::ReferenceType>(T)) {
      // Source &T, Target T. Check compatibility of Inner(S) and T.
      if (isTypeCompatible(Target, refS->getPointeeType())) {
        return true;
      }
    }
  }

  // 4. Writability Stripping (T# compatible with T)
  // Used for passing mutable variables to immutable args.
  // S->withAttributes(false, ...) effectively strips writability logic from
  // comparison.
  // 4. Writability Stripping (T# compatible with T)
  auto cleanT = Target->withAttributes(false, Target->IsNullable);
  auto cleanS = Source->withAttributes(false, Source->IsNullable);
  if (cleanT->equals(*cleanS)) {
      bool isIndirection = Target->isPointer() || Target->isReference() || Target->isSmartPointer();
      if (isIndirection && Target->IsWritable && !Source->IsWritable) {
          // It's technically true they match in base type, but Target demands mutability
          // that Source does not have. This is illegal for pointers/references!
          return false;
      }
      return true;
  }

  // 5. Raw may-zero widening (*T compatible with nul *T).
  if (auto ptrT = std::dynamic_pointer_cast<toka::PointerType>(Target)) {
    if (auto ptrS = std::dynamic_pointer_cast<toka::PointerType>(Source)) {
      if (ptrT->typeKind == toka::Type::RawPtr &&
          ptrS->typeKind == toka::Type::RawPtr &&
          ptrS->getPointeeType()->equals(*ptrT->getPointeeType())) {
        if (ptrT->IsNullable)
          return true;
        if (!ptrS->IsNullable)
          return true;
      }
    }
  }

  // 6. Physical null compatibility is raw-pointer-specific.
  if (S->isNullType()) {
    if (T->isRawPointer() && T->IsNullable)
      return true;
  }
  if (T->isNullType()) {
    if (S->isRawPointer() && S->IsNullable)
      return true;
  }



  // Use core compatibility (Source flows to Target)
  return S->isCompatibleWith(*T);
}



std::shared_ptr<toka::Type>
Sema::getDeepestUnderlyingType(std::shared_ptr<toka::Type> type) {
  if (!type)
    return nullptr;

  auto current = type;
  // Limit recursion to avoid infinite loops
  for (int i = 0; i < 20; ++i) {
    if (auto s = std::dynamic_pointer_cast<toka::ShapeType>(current)) {
      if (TypeAliasMap.count(s->Name)) {
        auto targetObj = resolveType(lowerAliasTarget(TypeAliasMap[s->Name]));
        if (targetObj) {
          current = targetObj;
          continue;
        }
      }
    }
    break;
  }
  return resolveType(current);
}

uint64_t Sema::getTypeSize(std::shared_ptr<toka::Type> t) {
  if (!t)
    return 0;
  if (t->isBoolean())
    return 1;
    
  uint64_t ptrSize = 8;
  if (!toka::Parser::TargetTriple.empty()) {
    std::string triple = toka::Parser::TargetTriple;
    bool is32 = (triple.find("wasm32") != std::string::npos ||
                 triple.find("i386") != std::string::npos ||
                 triple.find("i686") != std::string::npos ||
                 (triple.find("arm") != std::string::npos && triple.find("64") == std::string::npos && triple.find("armv8") == std::string::npos));
    if (is32) {
      ptrSize = 4;
    }
  }

  if (auto prim = std::dynamic_pointer_cast<toka::PrimitiveType>(t)) {
    if (prim->Name == "u8" || prim->Name == "i8") return 1;
    if (prim->Name == "u16" || prim->Name == "i16") return 2;
    if (prim->Name == "u32" || prim->Name == "i32" || prim->Name == "f32" || prim->Name == "char") return 4;
    if (prim->Name == "u64" || prim->Name == "i64" || prim->Name == "f64") return 8;
    if (prim->Name == "usize" || prim->Name == "isize") return ptrSize;
  }
  if (t->isPointer() || t->isReference())
    return ptrSize;
  if (t->isArray()) {
    auto arr = std::dynamic_pointer_cast<toka::ArrayType>(t);
    return arr->Size * getTypeSize(arr->ElementType);
  }
  if (auto st = std::dynamic_pointer_cast<toka::ShapeType>(t)) {
    ShapeDecl *Decl = st->Decl;
    if (!Decl && ShapeMap.count(st->Name))
      Decl = ShapeMap[st->Name];
    if (Decl) {
      if (Decl->Kind == ShapeKind::Union) {
        uint64_t maxS = 0;
        for (auto &m : Decl->Members) {
          uint64_t s = getTypeSize(getPhysicalType(m));
          if (s > maxS)
            maxS = s;
        }
        return maxS;
      } else if (Decl->Kind == ShapeKind::Struct) {
        uint64_t sum = 0;
        for (auto &m : Decl->Members) {
          sum += getTypeSize(m.ResolvedType);
        }
        return sum;
      }
    }
  }
  return 0; // Unknown
}

} // namespace toka
