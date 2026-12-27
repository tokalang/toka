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
#include "toka/InterfaceVersion.h"
#include "toka/MemberAccess.h"
#include "toka/Parser.h"
#include "toka/PathUtils.h"
#include "toka/SemanticEvidence.h"
#include "toka/Sema.h"
#include "toka/SourceManager.h"
#include "toka/Type.h"
#include <algorithm>
#include <array>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace toka {

static SourceLocation getLoc(ASTNode *Node) { return Node->Loc; }

struct CallArgPALFact {
  AccessPath Path;
  PALOperationClass Access;
  Expr *Node = nullptr;
};

class D3SpeculativeCallScope final {
public:
  explicit D3SpeculativeCallScope(unsigned &depth) : Depth(depth) { ++Depth; }
  D3SpeculativeCallScope(const D3SpeculativeCallScope &) = delete;
  D3SpeculativeCallScope &operator=(const D3SpeculativeCallScope &) = delete;
  ~D3SpeculativeCallScope() { --Depth; }

private:
  unsigned &Depth;
};

class Stage0FinalGenericArgumentScope final {
public:
  Stage0FinalGenericArgumentScope(std::vector<unsigned> &permitDepths,
                                  unsigned speculativeDepth, bool enabled)
      : PermitDepths(permitDepths), Enabled(enabled) {
    if (Enabled)
      PermitDepths.push_back(speculativeDepth);
  }
  Stage0FinalGenericArgumentScope(const Stage0FinalGenericArgumentScope &) =
      delete;
  Stage0FinalGenericArgumentScope &
  operator=(const Stage0FinalGenericArgumentScope &) = delete;
  ~Stage0FinalGenericArgumentScope() {
    if (Enabled)
      PermitDepths.pop_back();
  }

private:
  std::vector<unsigned> &PermitDepths;
  bool Enabled = false;
};

class Stage0CallTransferJournal final {
public:
  explicit Stage0CallTransferJournal(bool enabled) : Enabled(enabled) {
    if (Enabled)
      Checkpoint = SemanticEvidence::checkpointCallTransferJournal();
  }
  Stage0CallTransferJournal(const Stage0CallTransferJournal &) = delete;
  Stage0CallTransferJournal &
  operator=(const Stage0CallTransferJournal &) = delete;
  ~Stage0CallTransferJournal() {
    if (Enabled && !Finished)
      SemanticEvidence::rollbackCallTransferJournal(Checkpoint);
  }

  void commit() { Finished = true; }
  void rollback() {
    if (Enabled && !Finished)
      SemanticEvidence::rollbackCallTransferJournal(Checkpoint);
    Finished = true;
  }

private:
  bool Enabled = false;
  bool Finished = false;
  SemanticEvidence::CallTransferJournalCheckpoint Checkpoint;
};

static bool isShadowTransparentPostfix(TokenType op) {
  return op == TokenType::TokenWrite || op == TokenType::TokenNull ||
         op == TokenType::TokenNone;
}

static std::shared_ptr<Type>
shadowCarrierPayload(std::shared_ptr<Type> type) {
  while (auto outcome = std::dynamic_pointer_cast<MissOutcomeType>(type))
    type = outcome->PayloadType;
  return type;
}

static std::optional<PlaceId>
stage0PlaceIdentity(const AccessPath &path, const std::string &moduleOrigin) {
  if (!path || !path.RootLoc.isValid() || moduleOrigin.empty() ||
      !DiagnosticEngine::SrcMgr)
    return std::nullopt;
  const auto rootLocation =
      DiagnosticEngine::SrcMgr->getFullSourceLoc(path.RootLoc);
  if (!rootLocation.isValid())
    return std::nullopt;
  const std::string coordinate = std::to_string(rootLocation.Line) + ":" +
                                 std::to_string(rootLocation.Column);
  auto declaration = SemanticIdentityBuilder::declaration(
      moduleOrigin, "lexical-binding-owner:" + coordinate);
  if (!declaration)
    return std::nullopt;
  auto root = SemanticIdentityBuilder::rootSymbol(
      declaration.value(), "binding:" + path.RootName);
  if (!root)
    return std::nullopt;

  std::vector<PlaceProjection> projections;
  projections.reserve(path.Projections.size());
  for (const auto &projection : path.Projections) {
    switch (projection.Kind) {
    case AccessProjectionKind::Field: {
      auto field = SemanticIdentityBuilder::field(
          declaration.value(), "field:" + projection.Name);
      if (!field)
        return std::nullopt;
      projections.push_back(PlaceProjection::field(field.value()));
      break;
    }
    case AccessProjectionKind::ConstantIndex:
      projections.push_back(
          PlaceProjection::constantIndex(projection.Index));
      break;
    case AccessProjectionKind::DynamicIndex: {
      if (!projection.Loc.isValid())
        return std::nullopt;
      const auto location =
          DiagnosticEngine::SrcMgr->getFullSourceLoc(projection.Loc);
      if (!location.isValid())
        return std::nullopt;
      auto expression = SemanticIdentityBuilder::semanticNode(
          moduleOrigin, std::to_string(location.Line) + ":" +
                            std::to_string(location.Column) +
                            ":dynamic-index");
      if (!expression)
        return std::nullopt;
      projections.push_back(
          PlaceProjection::dynamicIndex(expression.value()));
      break;
    }
    case AccessProjectionKind::Dereference:
      projections.push_back(PlaceProjection::dereference());
      break;
    case AccessProjectionKind::ExternalValue:
      return std::nullopt; // Semantic dependency, never a physical place.
    case AccessProjectionKind::Unknown:
      projections.push_back(PlaceProjection::unknown());
      break;
    }
  }
  PlaceId result(root.value(), std::move(projections));
  return result.valid() ? std::optional<PlaceId>(std::move(result))
                        : std::nullopt;
}

static std::string stage0FallbackModuleOrigin(SourceLocation location) {
  if (!location.isValid() || !DiagnosticEngine::SrcMgr)
    return {};
  const auto full = DiagnosticEngine::SrcMgr->getFullSourceLoc(location);
  if (!full.isValid())
    return {};
  std::string path = PathUtils::normalize(full.FileName);
  const size_t tests = path.find("/tests/");
  if (tests != std::string::npos || path.rfind("tests/", 0) == 0) {
    std::string logical = tests != std::string::npos
                              ? "tests/" + path.substr(tests + 7)
                              : path;
    return "crate:workspace;module:" +
           PathUtils::stripTokaModuleExtension(std::move(logical));
  }
  const size_t lib = path.find("/lib/");
  if (lib != std::string::npos || path.rfind("lib/", 0) == 0) {
    std::string logical =
        lib != std::string::npos ? path.substr(lib + 5) : path.substr(4);
    return "crate:sdk;module:" +
           PathUtils::stripTokaModuleExtension(std::move(logical));
  }
  return {};
}

static Expr *stage0SurfaceSource(Expr *expression) {
  Expr *source = expression;
  while (source) {
    if (auto *cede = dynamic_cast<CedeExpr *>(source))
      source = cede->Value.get();
    else if (auto *unsafe = dynamic_cast<UnsafeExpr *>(source))
      source = unsafe->Expression.get();
    else if (auto *postfix = dynamic_cast<PostfixExpr *>(source);
             postfix && isShadowTransparentPostfix(postfix->Op))
      source = postfix->LHS.get();
    else
      break;
  }
  return source;
}

static TransferFormalMorphology
stage0Morphology(const std::shared_ptr<Type> &type) {
  auto payload = shadowCarrierPayload(type);
  if (!payload || payload->isUnknown())
    return TransferFormalMorphology::Indeterminate;
  if (payload->isUniquePtr())
    return TransferFormalMorphology::UniqueHandle;
  if (payload->isSharedPtr())
    return TransferFormalMorphology::SharedHandle;
  if (payload->isRawPointer())
    return TransferFormalMorphology::RawHandle;
  if (payload->isReference())
    return TransferFormalMorphology::Reference;
  if (payload->isFunction() || payload->isDynFn())
    return TransferFormalMorphology::Callable;
  return TransferFormalMorphology::DirectValue;
}

// Legacy thread-safety checks still key off the source spelling.  M1a.2 does
// not change those diagnostics; only shadow boundary facts use resolved
// declaration identity.
static bool isExecutionBoundaryCalleeName(std::string name) {
  size_t scopePos = name.rfind("::");
  if (scopePos != std::string::npos)
    name = name.substr(scopePos + 2);
  size_t genericPos = name.find('<');
  if (genericPos != std::string::npos)
    name = name.substr(0, genericPos);
  return name == "thread_spawn";
}

static bool isOwnedStateThreadCalleeName(std::string name) {
  size_t scopePos = name.rfind("::");
  if (scopePos != std::string::npos)
    name = name.substr(scopePos + 2);
  size_t genericPos = name.find('<');
  if (genericPos != std::string::npos)
    name = name.substr(0, genericPos);
  return name == "thread_spawn_with_state";
}

static ClosureExpr *findClosureExpr(Expr *E) {
  if (!E)
    return nullptr;
  if (auto *Clo = dynamic_cast<ClosureExpr *>(E))
    return Clo;
  if (auto *Cede = dynamic_cast<CedeExpr *>(E))
    return findClosureExpr(Cede->Value.get());
  if (auto *Pass = dynamic_cast<PassExpr *>(E))
    return findClosureExpr(Pass->Value.get());
  if (auto *Cast = dynamic_cast<CastExpr *>(E))
    return findClosureExpr(Cast->Expression.get());
  if (auto *Unary = dynamic_cast<UnaryExpr *>(E))
    return findClosureExpr(Unary->RHS.get());
  return nullptr;
}

// The execution-boundary check needs to follow a closure through the same
// transparent wrappers accepted by ordinary argument checking.  It must not,
// however, treat a variable as a literal: the binding's summary is the source
// of truth once a closure has escaped its AST node.
static VariableExpr *findVariableExpr(Expr *E) {
  if (!E)
    return nullptr;
  if (auto *Var = dynamic_cast<VariableExpr *>(E))
    return Var;
  if (auto *Cede = dynamic_cast<CedeExpr *>(E))
    return findVariableExpr(Cede->Value.get());
  if (auto *Pass = dynamic_cast<PassExpr *>(E))
    return findVariableExpr(Pass->Value.get());
  if (auto *Cast = dynamic_cast<CastExpr *>(E))
    return findVariableExpr(Cast->Expression.get());
  if (auto *Unary = dynamic_cast<UnaryExpr *>(E))
    return findVariableExpr(Unary->RHS.get());
  return nullptr;
}

static Expr *d3UnwrapSourceExpr(Expr *expression) {
  Expr *source = expression;
  while (source) {
    if (auto *cede = dynamic_cast<CedeExpr *>(source))
      source = cede->Value.get();
    else if (auto *unsafe = dynamic_cast<UnsafeExpr *>(source))
      source = unsafe->Expression.get();
    else if (auto *postfix = dynamic_cast<PostfixExpr *>(source);
             postfix && isShadowTransparentPostfix(postfix->Op))
      source = postfix->LHS.get();
    else
      break;
  }
  return source;
}

static VariableExpr *d3WholePlaceVariable(Expr *source) {
  if (auto *variable = dynamic_cast<VariableExpr *>(source))
    return variable;
  auto *unary = dynamic_cast<UnaryExpr *>(source);
  if (!unary || (unary->Op != TokenType::Caret &&
                 unary->Op != TokenType::Tilde &&
                 unary->Op != TokenType::Star &&
                 unary->Op != TokenType::MorphicIdentity))
    return nullptr;
  return dynamic_cast<VariableExpr *>(unary->RHS.get());
}

static bool d3ExpressionContainsEvaluatedCall(const Expr *expression);

static bool d3StatementContainsEvaluatedCall(const Stmt *statement) {
  if (!statement)
    return false;
  if (auto *block = dynamic_cast<const BlockStmt *>(statement)) {
    return std::any_of(block->Statements.begin(), block->Statements.end(),
                       [](const auto &child) {
                         return d3StatementContainsEvaluatedCall(child.get());
                       });
  }
  if (auto *init = dynamic_cast<const InitBlockStmt *>(statement))
    return d3StatementContainsEvaluatedCall(init->Body.get());
  if (auto *result = dynamic_cast<const ReturnStmt *>(statement))
    return d3ExpressionContainsEvaluatedCall(result->ReturnValue.get());
  if (auto *expr = dynamic_cast<const ExprStmt *>(statement))
    return d3ExpressionContainsEvaluatedCall(expr->Expression.get());
  if (auto *deleted = dynamic_cast<const DeleteStmt *>(statement))
    return d3ExpressionContainsEvaluatedCall(deleted->Expression.get());
  if (auto *unsafe = dynamic_cast<const UnsafeStmt *>(statement))
    return d3StatementContainsEvaluatedCall(unsafe->Statement.get());
  if (auto *freed = dynamic_cast<const FreeStmt *>(statement))
    return d3ExpressionContainsEvaluatedCall(freed->Expression.get()) ||
           d3ExpressionContainsEvaluatedCall(freed->Count.get());
  if (auto *decl = dynamic_cast<const VariableDecl *>(statement))
    return d3ExpressionContainsEvaluatedCall(decl->Init.get());
  if (auto *decl = dynamic_cast<const DestructuringDecl *>(statement))
    return d3ExpressionContainsEvaluatedCall(decl->Init.get());
  if (auto *guard = dynamic_cast<const GuardBindStmt *>(statement))
    return d3ExpressionContainsEvaluatedCall(guard->Target.get()) ||
           d3StatementContainsEvaluatedCall(guard->ElseBody.get());
  return false;
}

static bool d3ExpressionContainsEvaluatedCall(const Expr *expression) {
  if (!expression)
    return false;
  if (auto *call = dynamic_cast<const CallExpr *>(expression)) {
    if (call->ResolvedFn || call->ResolvedExtern || !call->ResolvedShape)
      return true;
    return std::any_of(call->Args.begin(), call->Args.end(),
                       [](const auto &argument) {
                         return d3ExpressionContainsEvaluatedCall(
                             argument.get());
                       });
  }
  if (dynamic_cast<const MethodCallExpr *>(expression))
    return true;
  if (auto *binary = dynamic_cast<const BinaryExpr *>(expression))
    return d3ExpressionContainsEvaluatedCall(binary->LHS.get()) ||
           d3ExpressionContainsEvaluatedCall(binary->RHS.get());
  if (auto *member = dynamic_cast<const MemberExpr *>(expression))
    return d3ExpressionContainsEvaluatedCall(member->Object.get());
  if (auto *index = dynamic_cast<const ArrayIndexExpr *>(expression)) {
    if (d3ExpressionContainsEvaluatedCall(index->Array.get()))
      return true;
    return std::any_of(index->Indices.begin(), index->Indices.end(),
                       [](const auto &value) {
                         return d3ExpressionContainsEvaluatedCall(value.get());
                       });
  }
  if (auto *value = dynamic_cast<const DereferenceExpr *>(expression))
    return d3ExpressionContainsEvaluatedCall(value->Expression.get());
  if (auto *value = dynamic_cast<const AddressOfExpr *>(expression))
    return d3ExpressionContainsEvaluatedCall(value->Expression.get());
  if (auto *value = dynamic_cast<const UnaryExpr *>(expression))
    return d3ExpressionContainsEvaluatedCall(value->RHS.get());
  if (auto *value = dynamic_cast<const PostfixExpr *>(expression))
    return d3ExpressionContainsEvaluatedCall(value->LHS.get());
  if (auto *value = dynamic_cast<const UnwrapPropagationExpr *>(expression))
    return d3ExpressionContainsEvaluatedCall(value->Base.get());
  if (auto *value = dynamic_cast<const CastExpr *>(expression))
    return d3ExpressionContainsEvaluatedCall(value->Expression.get());
  if (auto *value = dynamic_cast<const UnsafeExpr *>(expression))
    return d3ExpressionContainsEvaluatedCall(value->Expression.get());
  if (auto *value = dynamic_cast<const AwaitExpr *>(expression))
    return d3ExpressionContainsEvaluatedCall(value->Expression.get());
  if (auto *value = dynamic_cast<const WaitExpr *>(expression))
    return d3ExpressionContainsEvaluatedCall(value->Expression.get());
  if (auto *value = dynamic_cast<const StartExpr *>(expression))
    return d3ExpressionContainsEvaluatedCall(value->Expression.get());
  if (auto *value = dynamic_cast<const CedeExpr *>(expression))
    return d3ExpressionContainsEvaluatedCall(value->Value.get());
  if (auto *value = dynamic_cast<const PassExpr *>(expression))
    return d3ExpressionContainsEvaluatedCall(value->Value.get());
  if (auto *value = dynamic_cast<const SpreadExpr *>(expression))
    return d3ExpressionContainsEvaluatedCall(value->Base.get());
  if (auto *value = dynamic_cast<const ElisionExpr *>(expression))
    return d3ExpressionContainsEvaluatedCall(value->Target.get());
  if (auto *value = dynamic_cast<const BreakExpr *>(expression))
    return d3ExpressionContainsEvaluatedCall(value->Value.get());
  if (auto *array = dynamic_cast<const ArrayExpr *>(expression))
    return std::any_of(array->Elements.begin(), array->Elements.end(),
                       [](const auto &element) {
                         return d3ExpressionContainsEvaluatedCall(element.get());
                       });
  if (auto *array = dynamic_cast<const RepeatedArrayExpr *>(expression))
    return d3ExpressionContainsEvaluatedCall(array->Value.get()) ||
           d3ExpressionContainsEvaluatedCall(array->Count.get());
  if (auto *record = dynamic_cast<const AnonymousRecordExpr *>(expression))
    return std::any_of(record->Fields.begin(), record->Fields.end(),
                       [](const auto &field) {
                         return d3ExpressionContainsEvaluatedCall(
                             field.second.get());
                       });
  if (auto *record = dynamic_cast<const InitStructExpr *>(expression))
    return std::any_of(record->Members.begin(), record->Members.end(),
                       [](const auto &field) {
                         return d3ExpressionContainsEvaluatedCall(
                             field.second.get());
                       });
  if (auto *allocation = dynamic_cast<const AllocExpr *>(expression))
    return d3ExpressionContainsEvaluatedCall(allocation->Initializer.get()) ||
           d3ExpressionContainsEvaluatedCall(allocation->ArraySize.get());
  if (auto *allocation = dynamic_cast<const NewExpr *>(expression))
    return d3ExpressionContainsEvaluatedCall(allocation->Initializer.get()) ||
           d3ExpressionContainsEvaluatedCall(allocation->ArraySize.get());
  if (auto *array = dynamic_cast<const ArrayInitExpr *>(expression))
    return d3ExpressionContainsEvaluatedCall(array->Initializer.get()) ||
           d3ExpressionContainsEvaluatedCall(array->ArraySize.get());
  if (auto *conditional = dynamic_cast<const IfExpr *>(expression))
    return d3ExpressionContainsEvaluatedCall(conditional->Condition.get()) ||
           d3StatementContainsEvaluatedCall(conditional->Then.get()) ||
           d3StatementContainsEvaluatedCall(conditional->Else.get());
  if (auto *guard = dynamic_cast<const GuardExpr *>(expression))
    return d3ExpressionContainsEvaluatedCall(guard->Condition.get()) ||
           d3StatementContainsEvaluatedCall(guard->Then.get()) ||
           d3StatementContainsEvaluatedCall(guard->Else.get());
  if (auto *loop = dynamic_cast<const LoopExpr *>(expression))
    return d3ExpressionContainsEvaluatedCall(loop->Condition.get()) ||
           d3StatementContainsEvaluatedCall(loop->Body.get());
  if (auto *loop = dynamic_cast<const ForExpr *>(expression))
    return d3ExpressionContainsEvaluatedCall(loop->Collection.get()) ||
           d3StatementContainsEvaluatedCall(loop->Body.get()) ||
           d3StatementContainsEvaluatedCall(loop->ElseBody.get());
  if (auto *match = dynamic_cast<const MatchExpr *>(expression)) {
    if (d3ExpressionContainsEvaluatedCall(match->Target.get()))
      return true;
    return std::any_of(match->Arms.begin(), match->Arms.end(),
                       [](const auto &arm) {
                         return d3ExpressionContainsEvaluatedCall(
                                    arm->Guard.get()) ||
                                d3StatementContainsEvaluatedCall(
                                    arm->Body.get());
                       });
  }
  // A closure body is deferred and is not part of evaluating the literal.
  if (dynamic_cast<const ClosureExpr *>(expression))
    return false;
  return false;
}

static std::string d3PlaceStateName(PlaceStateFact fact) {
  std::string result;
  auto append = [&](const char *name) {
    if (!result.empty())
      result += '|';
    result += name;
  };
  if (fact.contains(PlaceState::Never))
    append("Never");
  if (fact.contains(PlaceState::Live))
    append("Live");
  if (fact.contains(PlaceState::Moved))
    append("Moved");
  return result.empty() ? "Bottom" : result;
}

static const char *d3PALStateName(PathState state) {
  switch (state) {
  case PathState::Free: return "Free";
  case PathState::BorrowedShared: return "BorrowedShared";
  case PathState::BorrowedMut: return "BorrowedMut";
  }
  return "Free";
}

static bool isMayZeroRawCedeSource(const Expr *expr) {
  auto *cede = dynamic_cast<const CedeExpr *>(expr);
  if (!cede || !cede->Value)
    return false;

  const Expr *source = cede->Value.get();
  while (auto *cast = dynamic_cast<const CastExpr *>(source))
    source = cast->Expression.get();
  if (!source || !source->ResolvedType)
    return false;

  auto sourceType = source->ResolvedType;
  return sourceType->isRawPointer() && sourceType->IsNullable;
}

static bool isMayZeroRawCedeDestination(const std::shared_ptr<Type> &type) {
  if (!type)
    return false;
  return type->isRawPointer() && type->IsNullable;
}

CallValueCategory Sema::classifyShadowCallValueCategory(
    Expr *argument, AccessPath &sourcePlace) {
  sourcePlace = {};
  Expr *source = argument;
  while (source) {
    if (auto *cede = dynamic_cast<CedeExpr *>(source)) {
      source = cede->Value.get();
    } else if (auto *postfix = dynamic_cast<PostfixExpr *>(source);
               postfix && isShadowTransparentPostfix(postfix->Op)) {
      source = postfix->LHS.get();
    } else if (auto *unsafe = dynamic_cast<UnsafeExpr *>(source)) {
      source = unsafe->Expression.get();
    } else {
      break;
    }
  }
  if (!source)
    return CallValueCategory::Indeterminate;
  // Like &(obj.field), this produces a reference value with a referent, not
  // a transferable source slot. The exact member path remains its dependency.
  if (isMemberReferenceConstruction(source))
    return CallValueCategory::Temporary;

  bool placeSyntax = dynamic_cast<VariableExpr *>(source) ||
                     dynamic_cast<MemberExpr *>(source) ||
                     dynamic_cast<ArrayIndexExpr *>(source) ||
                     dynamic_cast<DereferenceExpr *>(source);
  if (auto *unary = dynamic_cast<UnaryExpr *>(source)) {
    placeSyntax = unary->Op == TokenType::Caret ||
                  unary->Op == TokenType::Tilde ||
                  unary->Op == TokenType::Star ||
                  unary->Op == TokenType::MorphicIdentity;
  }
  if (!placeSyntax)
    return CallValueCategory::Temporary;

  AccessPath candidate = makeAccessPath(source);
  if (!candidate)
    return dynamic_cast<VariableExpr *>(source)
               ? CallValueCategory::Indeterminate
               : CallValueCategory::Temporary;

  SymbolInfo *root = nullptr;
  if (candidate.RootID != 0)
    CurrentScope->findSymbolByID(candidate.RootID, root);
  if (!root && !candidate.RootName.empty()) {
    std::string actualName;
    CurrentScope->findVariableWithDeref(candidate.RootName, root, actualName);
  }
  if (!root)
    return CallValueCategory::Indeterminate;

  if (auto *unary = dynamic_cast<UnaryExpr *>(source)) {
    const bool selectsExistingHandle =
        (unary->Op == TokenType::Caret && root->IsUnique()) ||
        (unary->Op == TokenType::Tilde && root->IsShared()) ||
        (unary->Op == TokenType::Star && root->TypeObj &&
         root->TypeObj->isRawPointer()) ||
        (unary->Op == TokenType::MorphicIdentity &&
         root->IsMorphicExempt);
    if (!selectsExistingHandle)
      return CallValueCategory::Temporary;
  }

  sourcePlace = candidate;
  return CallValueCategory::Place;
}

std::shared_ptr<Type> Sema::queryShadowCallArgumentType(
    Expr *argument, const std::shared_ptr<Type> &destinationType) {
  Expr *source = argument;
  while (source) {
    if (auto *cede = dynamic_cast<CedeExpr *>(source)) {
      source = cede->Value.get();
    } else if (auto *unsafe = dynamic_cast<UnsafeExpr *>(source)) {
      source = unsafe->Expression.get();
    } else if (auto *postfix = dynamic_cast<PostfixExpr *>(source);
               postfix && isShadowTransparentPostfix(postfix->Op)) {
      source = postfix->LHS.get();
    } else {
      break;
    }
  }
  if (!source)
    return toka::Type::fromString("unknown");

  if (auto *cast = dynamic_cast<CastExpr *>(source))
    return resolveType(cast->TargetTypeSyntax
                           ? Type::fromSyntax(cast->TargetTypeSyntax)
                           : Type::fromString(cast->TargetType),
                       false);
  if (auto *init = dynamic_cast<InitStructExpr *>(source))
    return resolveType(Type::fromString(init->ShapeName), false);
  if (auto *postfix = dynamic_cast<PostfixExpr *>(source))
    return queryShadowCallArgumentType(postfix->LHS.get(), destinationType);
  if (auto *closure = dynamic_cast<ClosureExpr *>(source)) {
    if (closure->ResolvedType && !closure->ResolvedType->isUnknown())
      return resolveType(closure->ResolvedType, false);
    if (destinationType &&
        (destinationType->isFunction() || destinationType->isDynFn()))
      return resolveType(destinationType, false);
    return toka::Type::fromString("unknown");
  }
  if (auto *call = dynamic_cast<CallExpr *>(source)) {
    if (call->ResolvedFn && call->ResolvedFn->ResolvedReturnType)
      return resolveType(call->ResolvedFn->ResolvedReturnType, false);
    if (call->ResolvedExtern)
      return resolveType(
          call->ResolvedExtern->ReturnTypeSyntax
              ? Type::fromSyntax(call->ResolvedExtern->ReturnTypeSyntax)
              : Type::fromString(call->ResolvedExtern->ReturnType),
          false);
    SymbolInfo *callee = nullptr;
    std::string actualName = call->Callee;
    if (CurrentScope && CurrentScope->findVariableWithDeref(
                            call->Callee, callee, actualName) &&
        callee && callee->ASTPtr && callee->TypeObj) {
      if (callee->TypeObj->toString() == "fn") {
        auto *function = static_cast<FunctionDecl *>(callee->ASTPtr);
        return function->ResolvedReturnType
                   ? resolveType(function->ResolvedReturnType, false)
                   : resolveType(Type::fromString(function->ReturnType),
                                 false);
      }
      if (callee->TypeObj->toString() == "extern") {
        auto *external = static_cast<ExternDecl *>(callee->ASTPtr);
        return resolveType(external->ReturnTypeSyntax
                               ? Type::fromSyntax(external->ReturnTypeSyntax)
                               : Type::fromString(external->ReturnType),
                           false);
      }
    }
    return toka::Type::fromString("unknown");
  }
  if (auto *method = dynamic_cast<MethodCallExpr *>(source)) {
    auto objectType =
        queryShadowCallArgumentType(method->Object.get(), nullptr);
    auto resolvedObject = objectType ? resolveType(objectType, false) : nullptr;
    std::string owner =
        resolvedObject ? Type::stripMorphology(resolvedObject->getSoulName())
                       : std::string{};
    if (MethodDecls.count(owner) && MethodDecls[owner].count(method->Method)) {
      auto *declaration = MethodDecls[owner][method->Method];
      return declaration->ResolvedReturnType
                 ? resolveType(declaration->ResolvedReturnType, false)
                 : resolveType(Type::fromString(declaration->ReturnType),
                               false);
    }
    if (MethodMap.count(owner) && MethodMap[owner].count(method->Method))
      return resolveType(Type::fromString(MethodMap[owner][method->Method]),
                         false);
    return toka::Type::fromString("unknown");
  }

  if (auto *address = dynamic_cast<AddressOfExpr *>(source)) {
    if (destinationType && destinationType->isReference())
      return resolveType(destinationType, false);
    auto referent =
        queryShadowCallArgumentType(address->Expression.get(), nullptr);
    return referent && !referent->isUnknown()
               ? std::make_shared<ReferenceType>(referent)
               : toka::Type::fromString("unknown");
  }

  if (auto *unary = dynamic_cast<UnaryExpr *>(source)) {
    if (unary->Op == TokenType::Ampersand) {
      if (destinationType && destinationType->isReference())
        return resolveType(destinationType, false);
      auto referent =
          queryShadowCallArgumentType(unary->RHS.get(), nullptr);
      return referent && !referent->isUnknown()
                 ? std::make_shared<ReferenceType>(referent)
                 : toka::Type::fromString("unknown");
    }
    return queryShadowCallArgumentType(unary->RHS.get(), destinationType);
  }
  if (auto *member = dynamic_cast<MemberExpr *>(source)) {
    auto objectType =
        queryShadowCallArgumentType(member->Object.get(), nullptr);
    auto resolvedObject = objectType ? resolveType(objectType, false) : nullptr;
    auto shape = std::dynamic_pointer_cast<ShapeType>(
        resolvedObject ? resolvedObject->getSoulType() : nullptr);
    ShapeDecl *declaration = shape ? shape->Decl : nullptr;
    if (!declaration && resolvedObject)
      declaration =
          findVisibleShapeDecl(resolvedObject->getSoulName(), member->Loc);
    if (declaration) {
      for (const auto &field : declaration->Members) {
        if (stripMemberAccessMarkers(field.Name) !=
            stripMemberAccessMarkers(member->Member))
          continue;
        auto type = resolveType(Sema::getPhysicalType(field), false);
        const auto access = parseMemberAccess(member->Member);
        if (type && (access.Prefix == "&" || access.Prefix == "&#") &&
            !type->isReference()) {
          auto referent = (access.Prefix == "&" &&
                           (type->isUniquePtr() || type->isSharedPtr()))
                              ? type->getSoulType() : type;
          return std::make_shared<ReferenceType>(referent);
        }
        return type;
      }
    }
    return toka::Type::fromString("unknown");
  }
  if (auto *index = dynamic_cast<ArrayIndexExpr *>(source)) {
    auto arrayType = queryShadowCallArgumentType(index->Array.get(), nullptr);
    auto resolvedArray = arrayType ? resolveType(arrayType, false) : nullptr;
    if (resolvedArray && resolvedArray->isArray())
      return resolveType(resolvedArray->getArrayElementType(), false);
    if (resolvedArray &&
        (resolvedArray->isPointer() || resolvedArray->isSmartPointer()))
      return resolveType(resolvedArray->getPointeeType(), false);
    return toka::Type::fromString("unknown");
  }

  if (source->ResolvedType && !source->ResolvedType->isUnknown())
    return resolveType(source->ResolvedType, false);

  if (auto *variable = dynamic_cast<VariableExpr *>(source)) {
    SymbolInfo *info = nullptr;
    std::string actualName = variable->Name;
    if (CurrentScope && CurrentScope->findVariableWithDeref(
                            variable->Name, info, actualName) &&
        info && info->TypeObj)
      return resolveType(info->TypeObj, false);
    return toka::Type::fromString("unknown");
  }
  if (auto *number = dynamic_cast<NumberExpr *>(source)) {
    if (destinationType &&
        (destinationType->isInteger() || destinationType->isAddrType() ||
         destinationType->isOAddrType()))
      return resolveType(destinationType, false);
    if (number->Value > 9223372036854775807ULL)
      return toka::Type::fromString("u64");
    if (number->Value > 2147483647)
      return toka::Type::fromString("i64");
    return toka::Type::fromString("i32");
  }
  if (dynamic_cast<FloatExpr *>(source)) {
    if (destinationType && destinationType->isFloatingPoint())
      return resolveType(destinationType, false);
    return toka::Type::fromString("f64");
  }
  if (dynamic_cast<BoolExpr *>(source))
    return toka::Type::fromString("bool");
  if (dynamic_cast<CharLiteralExpr *>(source)) {
    if (destinationType && destinationType->isInteger())
      return resolveType(destinationType, false);
    return toka::Type::fromString("char");
  }
  if (dynamic_cast<ViewStringExpr *>(source))
    return resolveType(toka::Type::fromString("str"), false);
  if (dynamic_cast<StringExpr *>(source))
    return resolveType(destinationType ? destinationType
                                       : toka::Type::fromString("cstr"),
                       false);
  if (dynamic_cast<NullExpr *>(source))
    return toka::Type::fromString("null");
  return toka::Type::fromString("unknown");
}

std::shared_ptr<Type> Sema::queryExplicitCedeStage0NonCallType(
    Expr *value, const std::shared_ptr<Type> &destinationType) {
  Expr *source = value;
  while (source) {
    if (auto *cede = dynamic_cast<CedeExpr *>(source))
      source = cede->Value.get();
    else if (auto *unsafe = dynamic_cast<UnsafeExpr *>(source))
      source = unsafe->Expression.get();
    else if (auto *postfix = dynamic_cast<PostfixExpr *>(source);
             postfix && isShadowTransparentPostfix(postfix->Op))
      source = postfix->LHS.get();
    else
      break;
  }
  if (!source)
    return toka::Type::fromString("unknown");
  if (auto *cast = dynamic_cast<CastExpr *>(source)) {
    if (cast->RawWriteRequest && cast->ResolvedType)
      return resolveExplicitCedeStage0TypeReadOnly(cast->ResolvedType);
    return resolveExplicitCedeStage0TypeReadOnly(
        cast->TargetTypeSyntax ? Type::fromSyntax(cast->TargetTypeSyntax)
                               : Type::fromString(cast->TargetType));
  }
  if (auto *allocation = dynamic_cast<NewExpr *>(source)) {
    auto payload = resolveExplicitCedeStage0TypeReadOnly(
        allocation->TypeSyntax ? Type::fromSyntax(allocation->TypeSyntax)
                               : Type::fromString(allocation->Type));
    if (!payload || payload->isUnknown())
      return toka::Type::fromString("unknown");
    if (allocation->ArraySize)
      payload = std::make_shared<SliceType>(payload);
    return std::make_shared<UniquePointerType>(payload);
  }
  if (auto *binary = dynamic_cast<BinaryExpr *>(source)) {
    if (binary->Op == "==" || binary->Op == "!=" || binary->Op == "<" ||
        binary->Op == "<=" || binary->Op == ">" || binary->Op == ">=" ||
        binary->Op == "&&" || binary->Op == "||" || binary->Op == "is")
      return toka::Type::fromString("bool");
    auto left =
        queryExplicitCedeStage0NonCallType(binary->LHS.get(), destinationType);
    auto right = queryExplicitCedeStage0NonCallType(binary->RHS.get(), left);
    const bool scalarArithmetic =
        binary->Op == "+" || binary->Op == "-" || binary->Op == "*" ||
        binary->Op == "/" || binary->Op == "%" || binary->Op == "&" ||
        binary->Op == "|" || binary->Op == "^" || binary->Op == "<<" ||
        binary->Op == ">>";
    if (scalarArithmetic && left && right &&
        ((left->isInteger() && right->isInteger()) ||
         (left->isFloatingPoint() && right->isFloatingPoint())) &&
        Type::stripMorphology(left->getSoulName()) ==
            Type::stripMorphology(right->getSoulName())) {
      // A writable field is still just a scalar value when used as an
      // arithmetic operand. Its binding permission does not become a
      // permission on the newly computed result.
      return resolveExplicitCedeStage0TypeReadOnly(
          Type::fromString(Type::stripMorphology(left->getSoulName())));
    }
    if (left && right && !left->isUnknown() && !right->isUnknown() &&
        (left->equals(*right) || (left->typeKind == right->typeKind &&
                                  left->getSoulName() == right->getSoulName())))
      return left;
    if (destinationType && right && !right->isUnknown() &&
        (destinationType->equals(*right) ||
         (destinationType->typeKind == right->typeKind &&
          destinationType->getSoulName() == right->getSoulName())))
      return resolveExplicitCedeStage0TypeReadOnly(destinationType);
    return toka::Type::fromString("unknown");
  }
  if (auto *variable = dynamic_cast<VariableExpr *>(source)) {
    SymbolInfo *info = nullptr;
    std::string actualName;
    if (CurrentScope &&
        CurrentScope->findVariableWithDeref(variable->Name, info, actualName) &&
        info && info->TypeObj) {
      auto type = resolveExplicitCedeStage0TypeReadOnly(info->TypeObj);
      // A morphic binding (for example a match payload named `'value`)
      // denotes the binding's resolved morphology itself.  Unlike an ordinary
      // un-hatted owner spelling, it must not be silently de-hatted into the
      // payload view during read-only preflight.
      const bool preservesResolvedMorphology =
          variable->IsMorphicExempt || info->IsMorphicExempt;
      if (type && (type->isUniquePtr() || type->isSharedPtr()) &&
          !preservesResolvedMorphology)
        return resolveExplicitCedeStage0TypeReadOnly(type->getPointeeType());
      if (type && type->isReference() &&
          (!destinationType || !destinationType->isReference()))
        return resolveExplicitCedeStage0TypeReadOnly(type->getPointeeType());
      if (type && type->isRawPointer() && !m_IsAssignmentTarget &&
          !preservesResolvedMorphology &&
          !(type->getPointeeType() &&
            (type->getPointeeType()->isSlice() ||
             type->getPointeeType()->isArray())) &&
          (!type->IsNullable || hasActiveNonZeroFact(actualName)))
        return resolveExplicitCedeStage0TypeReadOnly(type->getPointeeType());
      return type;
    }
  }
  if (auto *member = dynamic_cast<MemberExpr *>(source)) {
    auto objectType =
        queryExplicitCedeStage0NonCallType(member->Object.get(), nullptr);
    auto resolvedObject = resolveExplicitCedeStage0TypeReadOnly(objectType);
    auto shape = std::dynamic_pointer_cast<ShapeType>(
        resolvedObject ? resolvedObject->getSoulType() : nullptr);
    ShapeDecl *declaration = shape ? shape->Decl : nullptr;
    if (!declaration && resolvedObject) {
      auto found = ShapeMap.find(resolvedObject->getSoulName());
      if (found != ShapeMap.end())
        declaration = found->second;
    }
    if (!declaration)
      return toka::Type::fromString("unknown");
    const MemberAccessIntent access = parseMemberAccess(member->Member);
    for (const auto &field : declaration->Members) {
      if (Type::stripMorphology(field.Name) != access.MemberName)
        continue;
      auto type = resolveExplicitCedeStage0TypeReadOnly(getPhysicalType(field));
      const size_t index = &field - declaration->Members.data();
      auto contract = projectGenericFieldContract(member->Object.get(), declaration, index);
      if (type && (access.Prefix == "&" || access.Prefix == "&#") &&
          !type->isReference()) {
        // Match normal member elaboration. The field/owner capability checks
        // remain independent of this type; the destination grants no authority.
        auto referent = (access.Prefix == "&" &&
                         (type->isUniquePtr() || type->isSharedPtr()))
                            ? type->getSoulType() : type;
        return std::make_shared<ReferenceType>(referent);
      }
      if (type && access.Prefix.empty() && !access.IsMorphicIdentity &&
          !(contract && contract->isWholeValue())) {
        if (type->isRawPointer()) {
          if (!m_IsAssignmentTarget &&
              !(type->getPointeeType() &&
                (type->getPointeeType()->isSlice() ||
                 type->getPointeeType()->isArray())) &&
              (!type->IsNullable ||
               hasActiveNonZeroFact(getPathString(member))))
            return resolveExplicitCedeStage0TypeReadOnly(type->getPointeeType());
          return type;
        }
        return resolveExplicitCedeStage0TypeReadOnly(type->getSoulType());
      }
      if (type && type->isRawPointer() && !access.Prefix.empty()) {
        size_t declRawD = 0;
        const size_t maxDeclRawD =
            (declaration && declaration->InstantiationTemplate &&
             !field.Permission.HandleLayers.empty())
                ? field.Permission.HandleLayers.size()
                : std::numeric_limits<size_t>::max();
        for (auto cur = type;
             cur && cur->isRawPointer() && declRawD < maxDeclRawD;
             cur = cur->getPointeeType()) {
          ++declRawD;
        }
        size_t reqRawHats = 0;
        for (char c : access.Prefix) {
          if (c == '*' || c == '?')
            ++reqRawHats;
        }
        if (reqRawHats == declRawD + 1) {
          if (destinationType && destinationType->isRawPointer())
            return resolveExplicitCedeStage0TypeReadOnly(destinationType);
          return std::make_shared<RawPointerType>(type);
        }
      }
      return type;
    }
    return toka::Type::fromString("unknown");
  }
  if (auto *address = dynamic_cast<AddressOfExpr *>(source)) {
    auto referent = queryExplicitCedeStage0NonCallType(
        address->Expression.get(), nullptr);
    if (destinationType && destinationType->isReference() &&
        canonicalizeAccessPath(makeAccessPath(address->Expression.get())))
      return resolveExplicitCedeStage0TypeReadOnly(destinationType);
    return referent && !referent->isUnknown()
               ? std::make_shared<ReferenceType>(referent)
               : toka::Type::fromString("unknown");
  }
  if (auto *unary = dynamic_cast<UnaryExpr *>(source)) {
    if (unary->Op == TokenType::Minus)
      return queryExplicitCedeStage0NonCallType(unary->RHS.get(),
                                                destinationType);
    if (unary->Op == TokenType::Bang)
      return Type::fromString("bool");
    if (unary->Op == TokenType::Star && destinationType &&
        destinationType->isRawPointer())
      return resolveExplicitCedeStage0TypeReadOnly(destinationType);
    if (unary->Op == TokenType::Ampersand) {
      if (destinationType && destinationType->isReference() &&
          canonicalizeAccessPath(makeAccessPath(unary->RHS.get())))
        return resolveExplicitCedeStage0TypeReadOnly(destinationType);
      auto referent =
          queryExplicitCedeStage0NonCallType(unary->RHS.get(), nullptr);
      return referent ? std::make_shared<ReferenceType>(referent)
                      : toka::Type::fromString("unknown");
    }
    SymbolInfo *info = nullptr;
    std::string actualName;
    if (auto *var = dynamic_cast<VariableExpr *>(unary->RHS.get())) {
      if (CurrentScope &&
          CurrentScope->findVariableWithDeref(var->Name, info, actualName) &&
          info) {
        if (m_IsAssignmentTarget && info->IsPlaceAlias && info->PlaceSlotType)
          return resolveExplicitCedeStage0TypeReadOnly(info->PlaceSlotType);
        if (info->TypeObj)
          return resolveExplicitCedeStage0TypeReadOnly(info->TypeObj);
      }
    }
    AccessPath path = canonicalizeAccessPath(makeAccessPath(unary->RHS.get()));
    if (path.RootID != 0)
      CurrentScope->findSymbolByID(path.RootID, info);
    if (info) {
      if (m_IsAssignmentTarget && info->IsPlaceAlias && info->PlaceSlotType)
        return resolveExplicitCedeStage0TypeReadOnly(info->PlaceSlotType);
      if (info->TypeObj)
        return resolveExplicitCedeStage0TypeReadOnly(info->TypeObj);
    }
    return toka::Type::fromString("unknown");
  }
  if (auto *index = dynamic_cast<ArrayIndexExpr *>(source)) {
    auto storage = queryExplicitCedeStage0NonCallType(index->Array.get(),
                                                      nullptr);
    storage = resolveExplicitCedeStage0TypeReadOnly(storage);
    if (storage && (storage->isPointer() || storage->isSmartPointer() ||
                    storage->isReference()))
      storage = resolveExplicitCedeStage0TypeReadOnly(
          storage->getPointeeType());
    if (storage && (storage->isArray() || storage->isSlice()))
      return resolveExplicitCedeStage0TypeReadOnly(
          storage->getArrayElementType());
    return toka::Type::fromString("unknown");
  }
  if (auto *arr = dynamic_cast<ArrayExpr *>(source)) {
    if (arr->Elements.empty()) {
      auto elem = destinationType && destinationType->isArray()
                      ? destinationType->getArrayElementType()
                      : Type::fromString("i32");
      return std::make_shared<ArrayType>(elem, 0);
    }
    std::shared_ptr<Type> expectedElem =
        destinationType && destinationType->isArray()
            ? destinationType->getArrayElementType()
            : nullptr;
    auto firstElemType =
        queryExplicitCedeStage0NonCallType(arr->Elements[0].get(), expectedElem);
    firstElemType = resolveExplicitCedeStage0TypeReadOnly(firstElemType);
    if (!firstElemType || firstElemType->isUnknown())
      return toka::Type::fromString("unknown");
    for (size_t i = 1; i < arr->Elements.size(); ++i) {
      auto nextElemType =
          queryExplicitCedeStage0NonCallType(arr->Elements[i].get(), firstElemType);
      nextElemType = resolveExplicitCedeStage0TypeReadOnly(nextElemType);
      if (!nextElemType || nextElemType->isUnknown())
        return toka::Type::fromString("unknown");
      if (!firstElemType->equals(*nextElemType) &&
          !(firstElemType->typeKind == nextElemType->typeKind &&
            firstElemType->getSoulName() == nextElemType->getSoulName()))
        return toka::Type::fromString("unknown");
    }
    return std::make_shared<ArrayType>(firstElemType, arr->Elements.size());
  }
  if (auto *repeat = dynamic_cast<RepeatedArrayExpr *>(source)) {
    std::shared_ptr<Type> expectedElem =
        destinationType && destinationType->isArray()
            ? destinationType->getArrayElementType()
            : nullptr;
    auto elemType =
        queryExplicitCedeStage0NonCallType(repeat->Value.get(), expectedElem);
    elemType = resolveExplicitCedeStage0TypeReadOnly(elemType);
    if (!elemType || elemType->isUnknown())
      return toka::Type::fromString("unknown");
    uint64_t size = 0;
    if (auto *num = dynamic_cast<NumberExpr *>(repeat->Count.get())) {
      size = num->Value;
    } else if (auto *var = dynamic_cast<VariableExpr *>(repeat->Count.get())) {
      SymbolInfo info;
      if (CurrentScope && CurrentScope->lookup(var->Name, info) && info.HasConstValue) {
        size = info.ConstValue;
      } else {
        return toka::Type::fromString("unknown");
      }
    } else {
      return toka::Type::fromString("unknown");
    }
    return std::make_shared<ArrayType>(elemType, size);
  }
  if (auto *init = dynamic_cast<InitStructExpr *>(source))
    return resolveExplicitCedeStage0TypeReadOnly(
        Type::fromString(init->ShapeName));
  if (auto *call = dynamic_cast<CallExpr *>(source)) {
    if (call->ResolvedFn && call->ResolvedFn->ResolvedReturnType)
      return resolveExplicitCedeStage0TypeReadOnly(
          call->ResolvedFn->ResolvedReturnType);
    if (call->ResolvedExtern)
      return resolveExplicitCedeStage0TypeReadOnly(
          call->ResolvedExtern->ReturnTypeSyntax
              ? Type::fromSyntax(call->ResolvedExtern->ReturnTypeSyntax)
              : Type::fromString(call->ResolvedExtern->ReturnType));
    if (auto external = ExternMap.find(call->Callee);
        external != ExternMap.end() && external->second) {
      auto *declaration = external->second;
      return resolveExplicitCedeStage0TypeReadOnly(
          declaration->ReturnTypeSyntax
              ? Type::fromSyntax(declaration->ReturnTypeSyntax)
              : Type::fromString(declaration->ReturnType));
    }
    // Before normal overload resolution has selected a declaration, a symbol
    // entry may name only one member of a visible overload set.  It is not a
    // proof of the call's return type.  Admit only a unique, non-generic direct
    // declaration; overloads, generics and callable values remain fail-closed.
    FunctionDecl *selected = nullptr;
    for (auto *candidate : GlobalFunctions) {
      if (!candidate || candidate->Name != call->Callee)
        continue;
      if (!candidate->GenericParams.empty() || selected)
        return toka::Type::fromString("unknown");
      selected = candidate;
    }
    if (selected && selected->ResolvedReturnType)
      return resolveExplicitCedeStage0TypeReadOnly(
          selected->ResolvedReturnType);
    if (call->ResolvedType && !call->ResolvedType->isUnknown())
      return resolveExplicitCedeStage0TypeReadOnly(call->ResolvedType);
    return toka::Type::fromString("unknown");
  }
  if (source->ResolvedType && !source->ResolvedType->isUnknown())
    return resolveExplicitCedeStage0TypeReadOnly(source->ResolvedType);
  if (auto *number = dynamic_cast<NumberExpr *>(source)) {
    if (destinationType && destinationType->isInteger())
      return destinationType;
    return Type::fromString(number->Value > 2147483647 ? "i64" : "i32");
  }
  if (dynamic_cast<BoolExpr *>(source))
    return Type::fromString("bool");
  if (dynamic_cast<FloatExpr *>(source))
    return destinationType && destinationType->isFloatingPoint()
               ? destinationType
               : Type::fromString("f64");
  if (dynamic_cast<CharLiteralExpr *>(source))
    return Type::fromString("char");
  if (dynamic_cast<ViewStringExpr *>(source))
    return resolveExplicitCedeStage0TypeReadOnly(Type::fromString("str"));
  if (dynamic_cast<StringExpr *>(source))
    return resolveExplicitCedeStage0TypeReadOnly(
        destinationType ? destinationType : Type::fromString("cstr"));
  if (dynamic_cast<NullExpr *>(source) && destinationType &&
      destinationType->isRawPointer() && destinationType->IsNullable)
    return resolveExplicitCedeStage0TypeReadOnly(destinationType);
  return toka::Type::fromString("unknown");
}

bool Sema::isConsumingCallableInvocation(const CallExpr *call) {
  if (!call || !CurrentScope)
    return false;
  SymbolInfo *binding = nullptr;
  std::string name;
  const auto &spelling = call->OriginalCallee.empty() ? call->Callee
                                                    : call->OriginalCallee;
  if (!CurrentScope->findVariableWithDeref(spelling, binding, name) ||
      !binding || !binding->TypeObj ||
      binding->TypeObj->toString() == "fn" ||
      binding->TypeObj->toString() == "extern")
    return false;
  auto type = resolveExplicitCedeStage0TypeReadOnly(binding->TypeObj);
  if (!type)
    return false;
  if (type->isFunction() || type->isDynFn())
    return getCallableReceiverMode(*type) == CallableReceiverMode::Consuming;
  if (auto shape = std::dynamic_pointer_cast<ShapeType>(type)) {
    const std::string shapeName = shape->Decl
        ? (shape->Decl->CodegenName.empty() ? shape->Decl->Name
                                          : shape->Decl->CodegenName)
        : shape->getSoulName();
    auto methods = MethodDecls.find(shapeName);
    if (!ImplMap.count(shapeName + "@Callable") || methods == MethodDecls.end())
      return false;
    auto callMethod = methods->second.find("call");
    if (callMethod == methods->second.end() || !callMethod->second)
      return false;
    const auto *formal = callMethod->second;
    return formal->IsClosureInvoke
        ? formal->ClosureReceiver == CallableReceiverMode::Consuming
        : !formal->Args.empty() && formal->Args.front().IsCeded;
  }
  return false;
}

bool Sema::isMemberReferenceConstruction(Expr *value) {
  auto *member = dynamic_cast<MemberExpr *>(value);
  if (!member) return false;
  const auto access = parseMemberAccess(member->Member);
  if (access.Prefix != "&" && access.Prefix != "&#") return false;
  auto object = resolveExplicitCedeStage0TypeReadOnly(
      queryExplicitCedeStage0NonCallType(member->Object.get(), nullptr));
  auto shape = std::dynamic_pointer_cast<ShapeType>(
      object ? object->getSoulType() : nullptr);
  if (!shape || !shape->Decl) return false;
  for (const auto &field : shape->Decl->Members) {
    if (stripMemberAccessMarkers(field.Name) !=
        stripMemberAccessMarkers(member->Member)) continue;
    auto physical = resolveExplicitCedeStage0TypeReadOnly(getPhysicalType(field));
    // Selecting a reference field preserves its target; it does not borrow
    // the local descriptor storing that reference.
    return physical && !physical->isUnknown() && !physical->isReference();
  }
  return false;
}

std::shared_ptr<Type>
Sema::resolveExplicitCedeStage0TypeReadOnly(const std::shared_ptr<Type> &type) {
  if (!type)
    return nullptr;
  if (auto pointer = std::dynamic_pointer_cast<PointerType>(type)) {
    auto pointee =
        resolveExplicitCedeStage0TypeReadOnly(pointer->getPointeeType());
    if (!pointee)
      return nullptr;
    auto result =
        std::dynamic_pointer_cast<PointerType>(pointer->withAttributes(
            pointer->IsWritable, pointer->IsNullable, pointer->IsBlocked));
    result->PointeeType = pointee;
    return result;
  }
  if (auto array = std::dynamic_pointer_cast<ArrayType>(type)) {
    auto element = resolveExplicitCedeStage0TypeReadOnly(array->ElementType);
    if (!element)
      return nullptr;
    return std::make_shared<ArrayType>(element, array->Size,
                                       array->SymbolicSize);
  }
  if (auto shape = std::dynamic_pointer_cast<ShapeType>(type)) {
    if (shape->Decl)
      return shape;
    if (!shape->GenericArgs.empty())
      return nullptr;
    auto alias = TypeAliasMap.find(shape->Name);
    if (alias != TypeAliasMap.end() && alias->second.GenericParams.empty()) {
      if (alias->second.IsStrong) {
        if (isNominalScalarReadOnly(shape))
          return shape; // Keep nominal identity; only property readers use its representation.
        // A layout lookup must not turn a nominal type into its alias target.
        // Materialization belongs to normal Sema; this reader only consumes it.
        auto declared = ShapeMap.find(shape->Name);
        if (declared == ShapeMap.end()) return nullptr;
        auto nominal = std::make_shared<ShapeType>(shape->Name);
        nominal->resolve(declared->second);
        return nominal->withAttributes(shape->IsWritable, shape->IsNullable,
                                       shape->IsBlocked);
      }
      auto target = alias->second.TargetSyntax
                        ? Type::fromSyntax(alias->second.TargetSyntax)
                        : Type::fromString(alias->second.Target);
      auto resolvedTarget = resolveExplicitCedeStage0TypeReadOnly(target);
      return resolvedTarget
                 ? resolvedTarget->withAttributes(
                       shape->IsWritable, shape->IsNullable, shape->IsBlocked)
                 : nullptr;
    }
    auto declaration = ShapeMap.find(shape->Name);
    if (declaration == ShapeMap.end())
      return nullptr;
    auto result = std::make_shared<ShapeType>(shape->Name);
    result->resolve(declaration->second);
    return result->withAttributes(shape->IsWritable, shape->IsNullable,
                                  shape->IsBlocked);
  }
  if (type->isUnknown())
    return nullptr;
  return type;
}

bool Sema::isNominalScalarReadOnly(const std::shared_ptr<Type> &type) const {
  auto current = type;
  std::set<const TypeAliasDecl *> visited;
  bool nominal = false;
  while (auto shape = std::dynamic_pointer_cast<ShapeType>(current)) {
    if (shape->Decl || shape->BypassesCurrentTypeAlias || !shape->GenericArgs.empty())
      return false;
    auto alias = TypeAliasMap.find(shape->Name);
    if (alias == TypeAliasMap.end() || !alias->second.Declaration ||
        !alias->second.TargetSyntax || !alias->second.GenericParams.empty() ||
        !visited.insert(alias->second.Declaration).second) return false;
    nominal |= alias->second.IsStrong;
    current = Type::fromSyntax(alias->second.TargetSyntax);
  }
  return nominal && current &&
      (current->isInteger() || current->isFloatingPoint() || current->isBoolean());
}

AccessCapability
Sema::queryExplicitCedeStage0AccessCapabilityReadOnly(Expr *value) {
  if (!value)
    return {};
  auto applyFlowCeiling = [&](AccessCapability capability) {
    const AccessPath path = canonicalizeAccessPath(makeAccessPath(value));
    if (path && m_PayloadFlowRestrictedPaths.count(path)) {
      capability.PayloadWritable = false;
      capability.PayloadFlowRestricted = true;
    }
    return capability;
  };
  if (auto *cast = dynamic_cast<CastExpr *>(value)) {
    if (cast->RawConstruction && cast->RawConstruction->SemaValidated)
      return applyFlowCeiling({true, false, false});
    if (cast->Kind == CastKind::Conversion && cast->Expression->ResolvedType &&
        cast->Expression->ResolvedType->isAddrType() && cast->ResolvedType && cast->ResolvedType->isRawPointer())
      return applyFlowCeiling({false, false, false});
    // A scalar value's local writability says nothing about the memory at the
    // numeric address. Do not carry scalar-copy permission through a raw cast.
    if (cast->Kind == CastKind::Conversion && cast->Expression->ResolvedType &&
        (cast->Expression->ResolvedType->isInteger() ||
         cast->Expression->ResolvedType->isFloatingPoint() ||
         cast->Expression->ResolvedType->isBoolean()) &&
        cast->ResolvedType && cast->ResolvedType->isRawPointer())
      return applyFlowCeiling({false, false, false});
    return queryExplicitCedeStage0AccessCapabilityReadOnly(
        cast->Expression.get());
  }
  if (auto *cede = dynamic_cast<CedeExpr *>(value))
    return queryExplicitCedeStage0AccessCapabilityReadOnly(cede->Value.get());
  if (auto *address = dynamic_cast<AddressOfExpr *>(value))
    return queryExplicitCedeStage0AccessCapabilityReadOnly(
        address->Expression.get());
  if (auto *postfix = dynamic_cast<PostfixExpr *>(value))
    return queryExplicitCedeStage0AccessCapabilityReadOnly(postfix->LHS.get());
  if (auto *unary = dynamic_cast<UnaryExpr *>(value); unary && unary->NativeSyncManagedSlotTarget)
    return getAccessCapability(unary);
  if (auto *unary = dynamic_cast<UnaryExpr *>(value)) {
    if (unary->Op == TokenType::Star) {
      if (unary->ResolvedType && unary->ResolvedType->isRawPointer() &&
          unary->ResolvedType->getPointeeType() &&
          unary->ResolvedType->getPointeeType()->isRawPointer()) {
        auto directPointee = unary->ResolvedType->getPointeeType();
        auto baseCap =
            queryExplicitCedeStage0AccessCapabilityReadOnly(unary->RHS.get());
        return applyFlowCeiling(
            {directPointee->IsWritable && !directPointee->IsBlocked,
             unary->ResolvedType->IsWritable || baseCap.HandleRebindable,
             false});
      }
      if (auto *innerUnary = dynamic_cast<UnaryExpr *>(unary->RHS.get());
          innerUnary && innerUnary->Op == TokenType::Star) {
        auto innerCap =
            queryExplicitCedeStage0AccessCapabilityReadOnly(innerUnary);
        const bool directPointeeWritable =
            innerUnary->IsRebindable &&
            (innerCap.HandleRebindable || innerCap.PayloadWritable);
        return applyFlowCeiling(
            {directPointeeWritable,
             unary->IsRebindable || innerCap.HandleRebindable, false});
      }
    }
    return queryExplicitCedeStage0AccessCapabilityReadOnly(unary->RHS.get());
  }
  if (auto *variable = dynamic_cast<VariableExpr *>(value)) {
    SymbolInfo *info = nullptr;
    std::string actualName = variable->Name;
    if (CurrentScope &&
        CurrentScope->findVariableWithDeref(variable->Name, info, actualName) &&
        info) {
      const bool rawPayload =
          m_InUnsafeContext && info->TypeObj && info->TypeObj->isRawPointer() &&
          info->TypeObj->getPointeeType() && info->TypeObj->getPointeeType()->IsWritable &&
          !info->TypeObj->getPointeeType()->IsBlocked;
      const bool multiRawDirectPointee =
          info->TypeObj && info->TypeObj->isRawPointer() &&
          info->TypeObj->getPointeeType() &&
          info->TypeObj->getPointeeType()->isRawPointer() &&
          info->TypeObj->getPointeeType()->IsWritable &&
          !info->TypeObj->getPointeeType()->IsBlocked;
      return applyFlowCeiling(
          {info->IsSoulMutable() || rawPayload || multiRawDirectPointee,
           info->Permission.IdentityRebindable, false});
    }
    return {};
  }
  if (auto *member = dynamic_cast<MemberExpr *>(value)) {
    auto base =
        queryExplicitCedeStage0AccessCapabilityReadOnly(member->Object.get());
    auto objectType = member->Object ? member->Object->ResolvedType : nullptr;
    if (!objectType)
      objectType =
          queryExplicitCedeStage0NonCallType(member->Object.get(), nullptr);
    auto resolvedObject = resolveExplicitCedeStage0TypeReadOnly(
        objectType ? objectType->getSoulType() : nullptr);
    auto shape = std::dynamic_pointer_cast<ShapeType>(resolvedObject);
    ShapeDecl *declaration = shape ? shape->Decl : nullptr;
    if (!declaration && resolvedObject) {
      auto found = ShapeMap.find(resolvedObject->getSoulName());
      if (found != ShapeMap.end())
        declaration = found->second;
    }
    if (!declaration)
      return applyFlowCeiling(
          {base.PayloadWritable, false, base.PayloadFlowRestricted});
    const MemberAccessIntent access = parseMemberAccess(member->Member);
    for (const auto &field : declaration->Members) {
      if (Type::stripMorphology(field.Name) != access.MemberName)
        continue;
      auto fieldType = getPhysicalType(field);
      if (fieldType && fieldType->isRawPointer()) {
        size_t declRawD = 0;
        for (auto cur = fieldType; cur && cur->isRawPointer();
             cur = cur->getPointeeType()) {
          ++declRawD;
        }
        struct RawHatCapInfo {
          bool HasNull = false;
          bool Rebindable = false;
        };
        std::vector<RawHatCapInfo> reqRawHats;
        for (size_t idx = 0; idx < access.Prefix.size(); ++idx) {
          char c = access.Prefix[idx];
          if (c == '*' || c == '?') {
            RawHatCapInfo h;
            h.HasNull = (c == '?');
            if (idx + 1 < access.Prefix.size() && access.Prefix[idx + 1] == '#') {
              h.Rebindable = true;
              ++idx;
            }
            reqRawHats.push_back(h);
          }
        }
        if (declRawD > 0 && reqRawHats.size() == declRawD + 1) {
          const bool slotWritable =
              reqRawHats[1].Rebindable && field.IsRebindable &&
              !field.IsRebindBlocked && base.PayloadWritable &&
              !base.PayloadFlowRestricted;
          return applyFlowCeiling(
              {slotWritable, reqRawHats[0].Rebindable, !slotWritable});
        }
        if (declRawD >= 2 && reqRawHats.size() == declRawD) {
          auto directPointee = fieldType->getPointeeType();
          const bool directWritable =
              directPointee && directPointee->IsWritable &&
              !directPointee->IsBlocked;
          return applyFlowCeiling(
              {directWritable,
               reqRawHats[0].Rebindable && field.IsRebindable &&
                   !field.IsRebindBlocked,
               !directWritable});
        }
      }
      const bool insulated =
          fieldType && (fieldType->isPointer() || fieldType->isSmartPointer() ||
                        fieldType->isReference());
      const bool rawDirectPointeeDeclared =
          m_InUnsafeContext && access.Prefix.empty() && fieldType &&
          fieldType->isRawPointer() && fieldType->getPointeeType() &&
          fieldType->getPointeeType()->isRawPointer() &&
          fieldType->getPointeeType()->IsWritable &&
          !fieldType->getPointeeType()->IsBlocked;
      const bool declaredPayload =
          field.IsValueMutable || field.Permission.SoulWritable ||
          rawDirectPointeeDeclared;
      const bool blockedPayload =
          field.IsValueBlocked || field.Permission.SoulBlocked ||
          ((field.IsMorphicExempt || isWholeGenericField(declaration, field)) && insulated &&
           (!fieldType->getPointeeType() || !fieldType->getPointeeType()->IsWritable ||
            fieldType->getPointeeType()->IsBlocked));
      const bool startsRestricted = insulated && !declaredPayload;
      return applyFlowCeiling(
          {!base.PayloadFlowRestricted && !blockedPayload &&
               (declaredPayload || (!insulated && base.PayloadWritable)),
           field.IsRebindable && !field.IsRebindBlocked,
           base.PayloadFlowRestricted || startsRestricted});
    }
    return applyFlowCeiling(
        {base.PayloadWritable, false, base.PayloadFlowRestricted});
  }
  if (auto *index = dynamic_cast<ArrayIndexExpr *>(value)) {
    auto base =
        queryExplicitCedeStage0AccessCapabilityReadOnly(index->Array.get());
    auto arrayType = index->Array ? index->Array->ResolvedType : nullptr;
    auto storage = resolveExplicitCedeStage0TypeReadOnly(arrayType);
    if (storage && storage->isRawPointer())
      storage = storage->getPointeeType();
    auto element = storage && storage->isArray()
                       ? storage->getArrayElementType()
                       : nullptr;
    const bool indirect =
        element && (element->isPointer() || element->isSmartPointer() ||
                    element->isReference());
    if (indirect) {
      auto soul = element->getPointeeType();
      return applyFlowCeiling(
          {base.PayloadWritable && soul && soul->IsWritable,
           m_InUnsafeContext && arrayType && arrayType->isRawPointer(),
           base.PayloadFlowRestricted});
    }
    return applyFlowCeiling(
        {base.PayloadWritable, false, base.PayloadFlowRestricted});
  }
  auto type = resolveExplicitCedeStage0TypeReadOnly(value->ResolvedType);
  if (type &&
      (type->isPointer() || type->isSmartPointer() || type->isReference())) {
    auto pointee = type->getPointeeType();
    return applyFlowCeiling({pointee && pointee->IsWritable, false, false});
  }
  return applyFlowCeiling({true, false, false});
}

std::optional<ValueOwnership> Sema::queryExplicitCedeStage0OwnershipReadOnly(
    const std::shared_ptr<Type> &type) {
  auto resolved = resolveExplicitCedeStage0TypeReadOnly(type);
  if (!resolved || resolved->isUnknown())
    return std::nullopt;
  if (isNominalScalarReadOnly(resolved))
    return ValueOwnership::Trivial;
  if (resolved->isRawPointer() || resolved->isReference() ||
      resolved->isSlice())
    return ValueOwnership::BorrowedView;
  if (resolved->isSharedPtr())
    return ValueOwnership::SharedHandle;
  if (resolved->isUniquePtr())
    return ValueOwnership::Owned;
  if (resolved->isArray()) {
    auto element = queryExplicitCedeStage0OwnershipReadOnly(
        resolved->getArrayElementType());
    if (!element)
      return std::nullopt;
    return *element == ValueOwnership::Owned ||
                   *element == ValueOwnership::SharedHandle
               ? ValueOwnership::Owned
               : ValueOwnership::Trivial;
  }
  if (!resolved->isShape())
    return ValueOwnership::Trivial;
  const std::string soul = Type::stripMorphology(resolved->getSoulName());
  if (soul == "str" || soul == "bytes" || soul == "cstr" ||
      soul == "ViewStrSplitIterator" || soul == "ViewStrLinesIterator")
    return ValueOwnership::BorrowedView;
  if (soul == "SlabID" || soul == "TimerHeap")
    return ValueOwnership::Trivial;
  if (soul == "string" || soul == "Bytes")
    return ValueOwnership::Owned;
  auto shapeType = std::dynamic_pointer_cast<ShapeType>(resolved);
  ShapeDecl *shape = shapeType ? shapeType->Decl : nullptr;
  if (shape) {
    if (m_UnboxedCycleDeclarations.count(shape))
      return std::nullopt;
    if (!m_Stage0OwnershipVisiting.insert(shape).second)
      return std::nullopt;
    struct VisitingShape {
      std::set<const ShapeDecl *> &Active;
      const ShapeDecl *Declaration;
      ~VisitingShape() { Active.erase(Declaration); }
    } visiting{m_Stage0OwnershipVisiting, shape};
    std::map<std::string, std::shared_ptr<Type>> substitutions;
    for (size_t index = 0;
         index < shape->GenericParams.size() &&
         index < shapeType->GenericArgs.size();
         ++index) {
      substitutions[shape->GenericParams[index].Name] =
          shapeType->GenericArgs[index];
    }
    bool ownsMember = shape->HasExplicitDrop;
    if (shape->IsCompilerSynthesized && shape->Name.rfind("__Closure_", 0) == 0) {
      auto foundMethods = MethodDecls.find(shape->Name);
      if (foundMethods != MethodDecls.end()) {
        auto callIt = foundMethods->second.find("call");
        if (callIt != foundMethods->second.end() && callIt->second &&
            callIt->second->IsClosureInvoke &&
            callIt->second->ClosureReceiver == CallableReceiverMode::Consuming)
          ownsMember = true;
        auto invIt = foundMethods->second.find("__invoke");
        if (invIt != foundMethods->second.end() && invIt->second &&
            invIt->second->IsClosureInvoke &&
            invIt->second->ClosureReceiver == CallableReceiverMode::Consuming)
          ownsMember = true;
      }
    }
    auto inspectMember = [&](const ShapeMember &member) {
      auto memberType = Sema::getPhysicalType(member);
      if (memberType && !substitutions.empty())
        memberType = memberType->substitute(substitutions);
      auto ownership = queryExplicitCedeStage0OwnershipReadOnly(memberType);
      if (!ownership)
        return false;
      ownsMember |= *ownership == ValueOwnership::Owned ||
                    *ownership == ValueOwnership::SharedHandle;
      return true;
    };
    bool structuralFactsComplete = true;
    for (const auto &member : shape->Members) {
      if (shape->Kind != ShapeKind::Enum && !inspectMember(member))
        structuralFactsComplete = false;
      for (const auto &submember : member.SubMembers) {
        if (!inspectMember(submember))
          structuralFactsComplete = false;
      }
    }
    if (structuralFactsComplete)
      return ownsMember ? ValueOwnership::Owned : ValueOwnership::Trivial;
  }

  std::optional<bool> analyzedHasDrop;
  bool propertyConflict = false;
  auto considerProperties = [&](const std::string &key,
                                const ShapeDecl *expectedDeclaration) {
    if (key.empty() || !expectedDeclaration)
      return;
    auto registered = ShapeMap.find(key);
    if (registered == ShapeMap.end() ||
        registered->second != expectedDeclaration)
      return;
    auto properties = m_ShapeProps.find(key);
    if (properties == m_ShapeProps.end() ||
        properties->second.Status != ShapeAnalysisStatus::Analyzed)
      return;
    if (analyzedHasDrop &&
        *analyzedHasDrop != properties->second.HasDrop) {
      propertyConflict = true;
      return;
    }
    analyzedHasDrop = properties->second.HasDrop;
  };
  considerProperties(soul, shape);
  if (shape)
    considerProperties(shape->Name, shape);

  if (shape && shape->InstantiationTemplate) {
    const ShapeDecl *templateShape = shape->InstantiationTemplate;
    auto recipe = Slice4CopyRecipes.find(templateShape);
    const bool argumentIndependentNoDrop =
        recipe != Slice4CopyRecipes.end() &&
        recipe->second.Kind == Slice4CopyRecipeKind::Always;
    if (argumentIndependentNoDrop) {
      auto properties = m_ShapeProps.find(templateShape->Name);
      if (properties != m_ShapeProps.end() &&
          properties->second.Status == ShapeAnalysisStatus::Analyzed &&
          !properties->second.HasDrop)
        considerProperties(templateShape->Name, templateShape);
    }
  }

  if (propertyConflict || !analyzedHasDrop)
    return std::nullopt;
  return *analyzedHasDrop ? ValueOwnership::Owned : ValueOwnership::Trivial;
}

CallExecutionBoundary
Sema::classifyShadowExecutionBoundary(FunctionDecl *function) const {
  if (!function)
    return CallExecutionBoundary::None;
  FunctionDecl *identity = function;
  while (identity->TemplateOrigin)
    identity = identity->TemplateOrigin;

  ModuleScope *owner = nullptr;
  auto declarationOwner = DeclarationLexicalScopes.find(identity);
  if (declarationOwner != DeclarationLexicalScopes.end())
    owner = declarationOwner->second;
  if (!owner) {
    auto instanceOwner = InstantiationLexicalScopes.find(function);
    if (instanceOwner != InstantiationLexicalScopes.end())
      owner = instanceOwner->second;
  }
  if (!owner || !owner->IsTrustedSystemModule ||
      !owner->ShadowCoordinateKnown ||
      owner->ShadowLogicalModulePath != "std/thread")
    return CallExecutionBoundary::None;
  if (identity->Name == "thread_spawn" ||
      identity->Name == "thread_spawn_with_state")
    return CallExecutionBoundary::ThreadHandoff;
  return CallExecutionBoundary::None;
}

D3SourceLocation Sema::makeD3SourceLocation(SourceLocation location) const {
  D3SourceLocation result;
  if (!location.isValid() || !DiagnosticEngine::SrcMgr)
    return result;
  auto full = DiagnosticEngine::SrcMgr->getFullSourceLoc(location);
  if (!full.isValid())
    return result;
  result.File = PathUtils::canonicalize(full.FileName);
  result.Line = full.Line;
  result.Column = full.Column;
  return result;
}

D3CopyProof
Sema::lookupD3CopyProof(const std::shared_ptr<toka::Type> &type) const {
  if (!type || type->isUnknown())
    return D3CopyProof::Indeterminate;
  if (type->isUniquePtr() || type->isSharedPtr())
    return D3CopyProof::ProvenNonCopy;
  if ((type->isFunction() || type->isDynFn()) &&
      getCallableReceiverMode(*type) == CallableReceiverMode::Consuming)
    return D3CopyProof::ProvenNonCopy;
  if (type->isRawPointer() || type->isReference() || type->isFunction() ||
      type->isDynFn() || type->isVoid() || type->isUnit() ||
      type->isBoolean() || type->isInteger() || type->isFloatingPoint())
    return D3CopyProof::ProvenCopy;
  if (type->isArray())
    return D3CopyProof::Indeterminate;
  if (!type->isShape())
    return D3CopyProof::Indeterminate;
  auto shapeType = std::dynamic_pointer_cast<ShapeType>(type);
  if (!shapeType || !shapeType->Decl)
    return D3CopyProof::Indeterminate;
  auto proof = Slice4CopyProofs.find(shapeType->Decl);
  if (proof == Slice4CopyProofs.end())
    return D3CopyProof::Indeterminate;
  switch (proof->second) {
  case Slice1CopyProof::Unknown: return D3CopyProof::Indeterminate;
  case Slice1CopyProof::ProvenCopy: return D3CopyProof::ProvenCopy;
  case Slice1CopyProof::ProvenNonCopy: return D3CopyProof::ProvenNonCopy;
  }
  return D3CopyProof::Indeterminate;
}

bool Sema::preflightExplicitCallCedeAliases(
    const std::vector<std::unique_ptr<Expr>> &args,
    const std::vector<bool> &formalCeded,
    const std::vector<std::string> &formalNames) {
  if (!m_EnableSignatureDrivenCallCede || args.size() <= 1)
    return true;
  std::vector<AccessPath> paths(args.size());
  std::vector<bool> invalidates(args.size(), false);
  for (size_t index = 0; index < args.size(); ++index) {
    paths[index] = canonicalizeAccessPath(makeAccessPath(args[index].get()));
    invalidates[index] =
        index < formalCeded.size() && formalCeded[index] &&
        dynamic_cast<CedeExpr *>(args[index].get()) != nullptr;
    if (!invalidates[index])
      continue;
    const std::string subject = getPathString(args[index].get());
    const std::string parameter =
        index < formalNames.size() && !formalNames[index].empty()
            ? formalNames[index]
            : "arg" + std::to_string(index + 1);
    recordDecision(args[index].get(), SemanticRuleID::OwnCede001,
                   SemanticOperation::CedeObligation,
                   SemanticDecision::Allow, SemanticReason::CedeConsumed,
                   subject, parameter);
  }
  bool valid = true;
  for (size_t left = 0; left < paths.size(); ++left) {
    for (size_t right = left + 1; right < paths.size(); ++right) {
      if (!paths[left] || !paths[right] ||
          (!invalidates[left] && !invalidates[right]) ||
          !PALCheckerState.pathsOverlap(paths[left], paths[right]))
        continue;
      valid = false;
      error(args[right].get(), DiagID::ERR_CALL_ARGUMENT_ALIAS_CONFLICT,
            paths[right].toLegacyString(), paths[left].toLegacyString());
      PALConflict origin{paths[left], PathState::Free,
                         getLoc(args[left].get())};
      recordPALDecision(
          args[right].get(), SemanticRuleID::PALCall001,
          invalidates[right] ? PALOperationClass::Invalidation
                             : PALOperationClass::SharedPayloadBorrow,
          paths[right], origin, SemanticDecision::Reject,
          SemanticReason::OverlappingExclusiveAccess, true);
    }
  }
  return valid;
}

bool Sema::elaborateSignatureDrivenCedeArgument(
    std::unique_ptr<Expr> &argument,
    const std::shared_ptr<toka::Type> &argumentType,
    const std::shared_ptr<toka::Type> &formalType, bool commit,
    bool requireExplicitNamedSource) {
  if (!m_EnableSignatureDrivenCallCede || !argument || !argumentType ||
      !formalType || dynamic_cast<CedeExpr *>(argument.get()) ||
      argumentType->isUnknown())
    return false;

  auto sameTransferValueType = [&]() {
    if (formalType->equals(*argumentType))
      return true;
    if (formalType->isDynFn() && argumentType->isFunction()) {
      auto formalFn = std::static_pointer_cast<DynFnType>(formalType);
      auto argumentFn = std::static_pointer_cast<FunctionType>(argumentType);
      if (static_cast<int>(argumentFn->ReceiverMode) >
              static_cast<int>(formalFn->ReceiverMode) ||
          formalFn->ParamTypes.size() != argumentFn->ParamTypes.size() ||
          !isTypeCompatible(formalFn->ReturnType, argumentFn->ReturnType))
        return false;
      for (size_t index = 0; index < formalFn->ParamTypes.size(); ++index) {
        if (!isTypeCompatible(formalFn->ParamTypes[index],
                              argumentFn->ParamTypes[index]))
          return false;
      }
      return true;
    }
    if (argumentType->IsCede || formalType->typeKind != argumentType->typeKind ||
        (formalType->IsWritable && !argumentType->IsWritable) ||
        formalType->IsNullable != argumentType->IsNullable ||
        formalType->IsBlocked != argumentType->IsBlocked)
      return false;
    if (auto formalShape = std::dynamic_pointer_cast<ShapeType>(formalType)) {
      auto argumentShape = std::dynamic_pointer_cast<ShapeType>(argumentType);
      if (!argumentShape || !formalShape->Decl ||
          formalShape->Decl != argumentShape->Decl ||
          formalShape->VariantSuffix != argumentShape->VariantSuffix ||
          formalShape->GenericArgs.size() != argumentShape->GenericArgs.size())
        return false;
      for (size_t index = 0; index < formalShape->GenericArgs.size(); ++index) {
        const auto &formalArgument = formalShape->GenericArgs[index];
        const auto &actualArgument = argumentShape->GenericArgs[index];
        if (!formalArgument || !actualArgument ||
            formalArgument->canonicalIdentity() !=
                actualArgument->canonicalIdentity())
          return false;
      }
      return true;
    }
    if (formalType->isUniquePtr()) {
      auto formalPointee = formalType->getPointeeType();
      auto argumentPointee = argumentType->getPointeeType();
      return formalPointee && argumentPointee &&
             formalPointee->canonicalIdentity() ==
                 argumentPointee->canonicalIdentity();
    }
    return false;
  };
  if (!sameTransferValueType())
    return false;

  Expr *source = d3UnwrapSourceExpr(argument.get());
  if (m_EnableStage1ExplicitCallerCede && requireExplicitNamedSource &&
      isStage1NamedSource(argument.get()))
    return false;
  const bool wholeTemporary =
      source && !dynamic_cast<MemberExpr *>(source) &&
      !dynamic_cast<ArrayIndexExpr *>(source) &&
      !dynamic_cast<DereferenceExpr *>(source) && !makeAccessPath(source);
  const ValueOwnership temporaryOwnership = argumentType->valueOwnership(this);
  if (wholeTemporary &&
      (temporaryOwnership == ValueOwnership::Owned ||
       temporaryOwnership == ValueOwnership::SharedHandle)) {
    if (!commit)
      return true;
    auto implicit = std::make_unique<CedeExpr>(std::move(argument));
    implicit->Loc = implicit->Value->Loc;
    implicit->ResolvedType = argumentType;
    implicit->IsImplicitCallTransfer = true;
    implicit->IsFaultInjectedMissingCallTransfer =
        consumeMissingCallTransferFault(implicit->Value.get());
    argument = std::move(implicit);
    return true;
  }

  const D3TypeCategory category = classifyD3TypeCategory(argumentType);
  D3CopyProof copyProof = lookupD3CopyProof(argumentType);
  if (copyProof == D3CopyProof::Indeterminate && argumentType->isShape()) {
    copyProof = proveSlice4CopyType(argumentType)
                    ? D3CopyProof::ProvenCopy
                    : D3CopyProof::ProvenNonCopy;
  }
  auto owningClosurePlace = [&]() {
    if (!argumentType->isFunction() && !argumentType->isDynFn())
      return false;
    auto *variable = d3WholePlaceVariable(d3UnwrapSourceExpr(argument.get()));
    if (!variable)
      return false;
    SymbolInfo *info = nullptr;
    std::string actualName = variable->Name;
    if (!CurrentScope->findVariableWithDeref(variable->Name, info,
                                             actualName) ||
        !info || !info->HasClosureBoundarySummary)
      return false;
    for (const auto &capture : info->ClosureExplicitCaptures) {
      SymbolInfo *captureInfo = nullptr;
      std::string captureName = capture;
      if (!CurrentScope->findVariableWithDeref(capture, captureInfo,
                                               captureName) ||
          !captureInfo || !captureInfo->TypeObj ||
          lookupD3CopyProof(captureInfo->TypeObj) !=
              D3CopyProof::ProvenCopy)
        return true;
    }
    return false;
  }();
  if (!owningClosurePlace &&
      ((category != D3TypeCategory::Aggregate &&
        category != D3TypeCategory::OwnedIdentity &&
        category != D3TypeCategory::SharedIdentity) ||
       copyProof != D3CopyProof::ProvenNonCopy))
    return false;

  const bool projection = dynamic_cast<MemberExpr *>(source) ||
                          dynamic_cast<ArrayIndexExpr *>(source);
  if (projection) {
    if (!commit)
      return false;
    auto implicit = std::make_unique<CedeExpr>(std::move(argument));
    implicit->Loc = implicit->Value->Loc;
    implicit->IsImplicitCallTransfer = true;
    implicit->IsFaultInjectedMissingCallTransfer =
        consumeMissingCallTransferFault(implicit->Value.get());
    auto resolved = checkExpr(implicit.get(), formalType);
    implicit->ResolvedType = resolved ? resolved : argumentType;
    if (m_WarnImplicitCallMove) {
      std::string subject = getPathString(implicit.get());
      DiagnosticEngine::report(implicit->Loc,
                               DiagID::WARN_IMPLICIT_CALL_MOVE, subject);
    }
    argument = std::move(implicit);
    return true;
  }
  auto *variable = d3WholePlaceVariable(source);
  bool admitted = false;
  bool invalidate = false;
  std::string actualName;
  AccessPath sourcePath;

  if (variable) {
    SymbolInfo *sourceInfo = nullptr;
    Scope *sourceScope = nullptr;
    actualName = variable->Name;
    if (CurrentScope->findVariableWithDerefScope(
            variable->Name, sourceInfo, actualName, sourceScope) &&
        sourceInfo && sourceScope && sourceScope->Depth > 0 &&
        !sourceInfo->IsPlaceAlias &&
        hasExactlyPlaceState(sourceInfo->placeFact(), PlaceState::Live) &&
        (sourceInfo->IsDeclaredVariable || sourceInfo->IsFunctionParameter)) {
      bool eligibleBinding =
          sourceInfo->IsFunctionParameter && sourceInfo->IsCeded;
      if (!sourceInfo->IsFunctionParameter && sourceInfo->ASTPtr) {
        auto *declaration = dynamic_cast<VariableDecl *>(
            static_cast<ASTNode *>(sourceInfo->ASTPtr));
        eligibleBinding =
            declaration && m_LocalVariableOwners.count(declaration) &&
            m_LocalVariableOwners[declaration] == CurrentFunction;
      }
      if (eligibleBinding) {
        sourcePath = canonicalizeAccessPath(makeAccessPath(source));
        admitted = static_cast<bool>(sourcePath);
        invalidate = admitted;
      }
    }
  }

  if (!admitted)
    return false;

  if (!commit)
    return true;

  if (invalidate) {
    if (m_WarnImplicitCallMove) {
      std::string subject = getPathString(argument.get());
      if (subject.empty())
        subject = argument->toString();
      DiagnosticEngine::report(getLoc(argument.get()),
                               DiagID::WARN_IMPLICIT_CALL_MOVE, subject);
    }
    if (auto conflict = PALCheckerState.verifyInvalidation(sourcePath)) {
      error(argument.get(), DiagID::ERR_MOVE_BORROWED,
            conflict->displayPath());
      recordPALConflict(argument.get(), PALOperationClass::Invalidation,
                        sourcePath, *conflict);
    } else {
      CurrentScope->markMoved(actualName, getLoc(argument.get()));
      PALCheckerState.markMoved(sourcePath);
    }
  }

  auto implicit = std::make_unique<CedeExpr>(std::move(argument));
  implicit->Loc = implicit->Value->Loc;
  implicit->ResolvedType = argumentType;
  implicit->IsImplicitCallTransfer = true;
  implicit->IsFaultInjectedMissingCallTransfer =
      consumeMissingCallTransferFault(implicit->Value.get());
  argument = std::move(implicit);
  return true;
}

bool Sema::isStage1NamedSource(Expr *argument) {
  Expr *source = d3UnwrapSourceExpr(argument);
  return source && canonicalizeAccessPath(makeAccessPath(source));
}

Sema::CedeEvidenceV2Facts Sema::classifyCedeEvidenceV2(
    Expr *argument, const std::shared_ptr<toka::Type> &argumentType) {
  CedeEvidenceV2Facts result{"implicit", "Indeterminate", "Indeterminate"};
  auto *cede = dynamic_cast<CedeExpr *>(argument);
  if (cede)
    result.Spelling = cede->IsImplicitCallTransfer ? "implicit" : "explicit";

  Expr *source = cede ? cede->Value.get() : argument;
  const bool hasSourcePlace =
      static_cast<bool>(canonicalizeAccessPath(makeAccessPath(source)));
  const D3TypeCategory category = classifyD3TypeCategory(argumentType);
  const D3CopyProof copy = lookupD3CopyProof(argumentType);
  if (copy == D3CopyProof::ProvenCopy) {
    result.Transfer = "CopyValue";
    result.Source = cede && hasSourcePlace ? "InvalidatePlace" : "KeepLive";
  } else if (category == D3TypeCategory::BorrowedAggregate ||
             category == D3TypeCategory::RawOrReferenceIdentity ||
             category == D3TypeCategory::FunctionOrDynIdentity) {
    result.Transfer = "CopyIdentity";
    result.Source = cede && hasSourcePlace ? "InvalidatePlace" : "KeepLive";
  } else if (category == D3TypeCategory::SharedIdentity) {
    result.Transfer = "TransferShared";
    result.Source = hasSourcePlace ? "InvalidatePlace" : "NoSourcePlace";
  } else if (!hasSourcePlace) {
    result.Transfer = "ConsumeTemporary";
    result.Source = "NoSourcePlace";
  } else {
    result.Transfer = "MoveOwned";
    result.Source = "InvalidatePlace";
  }
  return result;
}

D3TypeCategory Sema::classifyD3TypeCategory(
    const std::shared_ptr<toka::Type> &type) const {
  if (!type || type->isUnknown())
    return D3TypeCategory::Indeterminate;
  if (type->isSharedPtr())
    return D3TypeCategory::SharedIdentity;
  if (type->isRawPointer() || type->isReference())
    return D3TypeCategory::RawOrReferenceIdentity;
  if (type->isFunction() || type->isDynFn())
    return D3TypeCategory::FunctionOrDynIdentity;
  if (type->isUniquePtr())
    return D3TypeCategory::OwnedIdentity;
  if (type->isBoolean() || type->isInteger() || type->isFloatingPoint() ||
      type->isUnit())
    return D3TypeCategory::Scalar;
  if (type->isShape()) {
    std::string soul = Type::stripMorphology(type->getSoulName());
    if (size_t scope = soul.rfind("::"); scope != std::string::npos)
      soul = soul.substr(scope + 2);
    if (soul == "str" || soul == "bytes" || soul == "cstr" ||
        soul == "ViewStrSplitIterator" || soul == "ViewStrLinesIterator")
      return D3TypeCategory::BorrowedAggregate;
    return D3TypeCategory::Aggregate;
  }
  if (type->isArray())
    return D3TypeCategory::Aggregate;
  return D3TypeCategory::Unsupported;
}

D3OwnershipProof Sema::lookupD3OwnershipProof(
    const std::shared_ptr<toka::Type> &type) const {
  if (!type || type->isUnknown())
    return D3OwnershipProof::Indeterminate;
  if (type->isRawPointer() || type->isReference() || type->isSlice())
    return D3OwnershipProof::Borrowed;
  if (type->isSharedPtr())
    return D3OwnershipProof::Shared;
  if (type->isUniquePtr())
    return D3OwnershipProof::Owned;
  if (type->isArray())
    return lookupD3OwnershipProof(type->getArrayElementType());
  if (!type->isShape())
    return D3OwnershipProof::Trivial;

  std::string soul = Type::stripMorphology(type->getSoulName());
  if (size_t scope = soul.rfind("::"); scope != std::string::npos)
    soul = soul.substr(scope + 2);
  if (soul == "str" || soul == "bytes" || soul == "cstr" ||
      soul == "ViewStrSplitIterator" || soul == "ViewStrLinesIterator")
    return D3OwnershipProof::Borrowed;
  if (soul == "string" || soul == "Bytes")
    return D3OwnershipProof::Owned;

  auto shapeType = std::dynamic_pointer_cast<ShapeType>(type);
  if (!shapeType || !shapeType->Decl)
    return D3OwnershipProof::Indeterminate;
  const ShapeDecl *shape = shapeType->Decl;
  if (shape->HasExplicitDrop || !shape->MangledDestructorName.empty())
    return D3OwnershipProof::Owned;
  auto properties = m_ShapeProps.find(shape->Name);
  if (properties == m_ShapeProps.end() && !shape->CodegenName.empty())
    properties = m_ShapeProps.find(shape->CodegenName);
  if (properties != m_ShapeProps.end() &&
      properties->second.Status == ShapeAnalysisStatus::Analyzed)
    return properties->second.HasDrop ? D3OwnershipProof::Owned
                                      : D3OwnershipProof::Trivial;
  return D3OwnershipProof::Indeterminate;
}

D3ObservationSentinel Sema::captureD3ObservationSentinel(
    CallExpr *call, Expr *actual) const {
  D3ObservationSentinel sentinel;
  sentinel.CallNodeIdentity = reinterpret_cast<uintptr_t>(call);
  sentinel.ActualNodeIdentity = reinterpret_cast<uintptr_t>(actual);
  sentinel.ResolvedFunctionIdentity =
      reinterpret_cast<uintptr_t>(call ? call->ResolvedFn : nullptr);
  sentinel.ArgumentCount = call ? call->Args.size() : 0;
  sentinel.Callee = call ? call->Callee : "";
  sentinel.ActualSyntax = actual ? actual->toString() : "";
  sentinel.ActualResolvedType =
      actual && actual->ResolvedType ? actual->ResolvedType->canonicalIdentity()
                                     : "";

  Expr *source = d3UnwrapSourceExpr(actual);
  if (auto *variable = d3WholePlaceVariable(source)) {
    SymbolInfo *info = nullptr;
    std::string actualName = variable->Name;
    if (CurrentScope && CurrentScope->findVariableWithDeref(
                            variable->Name, info, actualName) &&
        info) {
      sentinel.SourceSymbolId = info->SymbolID;
      sentinel.SourceIdentity = actualName;
      sentinel.SourcePlaceState = d3PlaceStateName(info->placeFact());
      sentinel.SourceInitMask = info->InitMask;
      sentinel.SourceMoved = info->Moved;
      sentinel.SourceUsed = info->HasBeenUsed;
      sentinel.SourceMutated = info->HasBeenMutated;
      sentinel.SourcePlaceAlias = info->IsPlaceAlias;
      sentinel.SourceBorrowedPath = info->BorrowedPath.toDebugString();
      sentinel.SourceDependencies.assign(info->LifeDependencySet.begin(),
                                         info->LifeDependencySet.end());
      AccessPath path;
      path.RootID = info->SymbolID;
      path.RootName = actualName;
      path.RootLoc = info->DeclLoc;
      sentinel.PALState = d3PALStateName(PALCheckerState.getState(path));
    }
  }
  if (sentinel.SourcePlaceState.empty())
    sentinel.SourcePlaceState = "NoSourcePlace";
  if (sentinel.PALState.empty())
    sentinel.PALState = "Free";

  sentinel.DiagnosticErrorCount = DiagnosticEngine::ErrorCount;
  for (const auto &record : DiagnosticEngine::records())
    sentinel.DiagnosticCodes.push_back(record.Code);
  sentinel.Evidence = SemanticEvidence::auditState();
  sentinel.Slice4CopyProofCount = Slice4CopyProofs.size();
  sentinel.CopyProofFactCount = CopyProofMap.size();
  auto resolved = actual ? actual->ResolvedType : nullptr;
  auto shapeType = std::dynamic_pointer_cast<ShapeType>(resolved);
  if (shapeType && shapeType->Decl) {
    auto proof = Slice4CopyProofs.find(shapeType->Decl);
    if (proof == Slice4CopyProofs.end()) {
      sentinel.ReferencedCopyProof = "Missing";
    } else {
      switch (proof->second) {
      case Slice1CopyProof::Unknown:
        sentinel.ReferencedCopyProof = "Unknown";
        break;
      case Slice1CopyProof::ProvenCopy:
        sentinel.ReferencedCopyProof = "ProvenCopy";
        break;
      case Slice1CopyProof::ProvenNonCopy:
        sentinel.ReferencedCopyProof = "ProvenNonCopy";
        break;
      }
    }
  }
  sentinel.LastDependencies.assign(m_LastLifeDependencies.begin(),
                                   m_LastLifeDependencies.end());
  sentinel.PrecomputingCaptures = m_IsPrecomputingCaptures;
  sentinel.ExpectedCedeTransfer = m_ExpectedCedeTransfer;
  sentinel.AllowPermissionSuffix = m_AllowPermissionSuffix;
  return sentinel;
}

AuthorityParentSentinel
Sema::captureAuthorityParentSentinel(Expr *actual) const {
  AuthorityParentSentinel sentinel;
  sentinel.NextNodeSerial = ASTNode::NextNodeSerial;
  sentinel.NextSymbolID = Scope::NextSymbolID;
  sentinel.DiagnosticErrorCount = DiagnosticEngine::ErrorCount;
  sentinel.DiagnosticRecordCount = DiagnosticEngine::records().size();
  sentinel.Evidence = SemanticEvidence::auditState();
  sentinel.CopyProofCount = Slice4CopyProofs.size();
  for (const auto &entry : Slice4CopyProofs) {
    const std::string identity =
        entry.first && entry.first->NominalId
            ? entry.first->NominalId->canonical()
            : (entry.first ? entry.first->Name : "<null>");
    sentinel.CopyProofFacts.push_back(
        identity + ":" + std::to_string(static_cast<int>(entry.second)));
  }
  for (const auto &entry : CopyProofMap)
    sentinel.CopyProofFacts.push_back(
        "legacy:" + entry.first + ":" +
        std::to_string(static_cast<int>(entry.second)));
  std::sort(sentinel.CopyProofFacts.begin(), sentinel.CopyProofFacts.end());
  sentinel.ShapePropertyCount = m_ShapeProps.size();
  for (const auto &entry : m_ShapeProps) {
    const auto &fact = entry.second;
    sentinel.ShapePropertyFacts.push_back(
        entry.first + ":" + std::to_string(static_cast<int>(fact.Status)) +
        ":" + (fact.HasDrop ? "1" : "0") + (fact.HasManualDrop ? "1" : "0") +
        (fact.HasRawPtr ? "1" : "0") + (fact.IsSend ? "1" : "0") +
        (fact.IsSync ? "1" : "0"));
  }
  sentinel.CleanupClassCount = m_AuthorityCleanupClassStore.size();
  for (const auto &entry : m_AuthorityCleanupClassStore.entries())
    sentinel.CleanupClassFacts.push_back(
        entry.Type.canonicalKey() + ":" + toString(entry.Kind) + ":" +
        toString(entry.Reason) + ":" + toString(entry.Source));
  if (m_AuthorityFullExpression)
    sentinel.FullExpressionIdentity =
        m_AuthorityFullExpression->Identity.canonicalKey();

  Expr *source = d3UnwrapSourceExpr(actual);
  if (auto *variable = d3WholePlaceVariable(source)) {
    SymbolInfo *info = nullptr;
    std::string name = variable->Name;
    if (CurrentScope &&
        CurrentScope->findVariableWithDeref(variable->Name, info, name) &&
        info) {
      sentinel.SourceSymbolID = info->SymbolID;
      sentinel.SourcePlaceState = d3PlaceStateName(info->placeFact());
      sentinel.SourceInitMask = info->InitMask;
    }
  }
  return sentinel;
}

void Sema::observeAuthorityFacts(Expr *actual) {
  if (!m_AuthorityFactsSession)
    return;
  AuthorityObservationReceipt receipt;
  auto location = makeD3SourceLocation(actual ? actual->Loc : SourceLocation{});
  receipt.File = location.File;
  receipt.Line = location.Line;
  receipt.Column = location.Column;

  if (!m_AuthorityFullExpression || !actual || !actual->Loc.isValid()) {
    m_AuthorityFactsSession->noteExclusion(
        AuthorityExclusionReason::UnsupportedFullExpressionRoot,
        std::move(receipt));
    return;
  }
  if (m_IsPrecomputingCaptures || m_D3SpeculativeCallDepth != 0) {
    m_AuthorityFactsSession->noteExclusion(
        AuthorityExclusionReason::NonFinalOrSpeculativeTraversal,
        std::move(receipt));
    return;
  }

  auto buildBefore = captureAuthorityParentSentinel(actual);
  auto completeBuildComparison = [&]() {
    auto after = captureAuthorityParentSentinel(actual);
    receipt.BuildDifferences = m_AuthorityFullExpression->BuildDifferences;
    auto local = differingAuthorityParentFields(buildBefore, after);
    receipt.BuildDifferences.insert(receipt.BuildDifferences.end(),
                                    local.begin(), local.end());
    std::sort(receipt.BuildDifferences.begin(), receipt.BuildDifferences.end());
    receipt.BuildDifferences.erase(std::unique(receipt.BuildDifferences.begin(),
                                               receipt.BuildDifferences.end()),
                                   receipt.BuildDifferences.end());
    receipt.BuildParentUnchanged = receipt.BuildDifferences.empty();
  };
  auto failFault = [&](AuthorityFaultPoint point) {
    if (!m_AuthorityFactsSession->takeFaultPoint(point, receipt.File))
      return false;
    completeBuildComparison();
    receipt.PublishParentUnchanged = true;
    receipt.RevisionSizeBefore =
        m_AuthorityFactsSession->revision()
            ? m_AuthorityFactsSession->revision()->size()
            : 0;
    receipt.RevisionSizeAfter = receipt.RevisionSizeBefore;
    m_AuthorityFactsSession->noteError(AuthorityBuildError::MalformedRevision,
                                       std::move(receipt));
    error(actual, DiagID::ERR_GENERIC_SEMA,
          std::string("internal M1b.2a fault: ") + toString(point));
    return true;
  };

  std::string observationKind = "expression";
  if (dynamic_cast<CedeExpr *>(actual))
    observationKind = "cede";
  else if (dynamic_cast<VariableExpr *>(actual))
    observationKind = "variable";
  else if (dynamic_cast<CallExpr *>(actual))
    observationKind = "call";
  else if (dynamic_cast<MemberExpr *>(actual))
    observationKind = "member";
  const std::string observationWitness = std::to_string(location.Line) + ":" +
                                         std::to_string(location.Column) + ":" +
                                         observationKind;
  auto observationNode =
      SemanticIdentityBuilder::semanticNode(location.File, observationWitness);
  if (!observationNode) {
    completeBuildComparison();
    m_AuthorityFactsSession->noteError(
        AuthorityBuildError::InvalidObservationIdentity, std::move(receipt));
    return;
  }
  auto observation = SemanticIdentityBuilder::authorityObservation(
      m_AuthorityFullExpression->Identity,
      observationNode.value().canonicalKey());
  if (!observation) {
    completeBuildComparison();
    m_AuthorityFactsSession->noteError(
        AuthorityBuildError::InvalidObservationIdentity, std::move(receipt));
    return;
  }
  receipt.FullExpression = m_AuthorityFullExpression->Identity;
  receipt.Observation = observation.value();
  if (failFault(AuthorityFaultPoint::AfterObservationIdentity))
    return;

  Expr *source = d3UnwrapSourceExpr(actual);
  auto *variable = d3WholePlaceVariable(source);
  if (!variable) {
    completeBuildComparison();
    const bool projection = dynamic_cast<MemberExpr *>(source) ||
                            dynamic_cast<ArrayIndexExpr *>(source) ||
                            dynamic_cast<DereferenceExpr *>(source);
    m_AuthorityFactsSession->noteExclusion(
        projection ? AuthorityExclusionReason::PlaceAliasOrProjection
                   : AuthorityExclusionReason::TemporaryOrMissingBinding,
        std::move(receipt));
    return;
  }

  SymbolInfo *info = nullptr;
  Scope *sourceScope = nullptr;
  std::string actualName = variable->Name;
  if (!CurrentScope->findVariableWithDerefScope(variable->Name, info,
                                                actualName, sourceScope) ||
      !info || !sourceScope) {
    completeBuildComparison();
    m_AuthorityFactsSession->noteExclusion(
        AuthorityExclusionReason::TemporaryOrMissingBinding,
        std::move(receipt));
    return;
  }
  if (sourceScope->Depth == 0) {
    completeBuildComparison();
    m_AuthorityFactsSession->noteExclusion(
        AuthorityExclusionReason::GlobalOrSourceHiddenBinding,
        std::move(receipt));
    return;
  }
  if (info->IsPlaceAlias) {
    completeBuildComparison();
    m_AuthorityFactsSession->noteExclusion(
        AuthorityExclusionReason::PlaceAliasOrProjection, std::move(receipt));
    return;
  }
  if (!hasExactlyPlaceState(info->placeFact(), PlaceState::Never) &&
      !hasExactlyPlaceState(info->placeFact(), PlaceState::Live) &&
      !hasExactlyPlaceState(info->placeFact(), PlaceState::Moved)) {
    completeBuildComparison();
    m_AuthorityFactsSession->noteExclusion(
        AuthorityExclusionReason::UnsupportedPartialState, std::move(receipt));
    return;
  }

  auto *declaration =
      info->ASTPtr
          ? dynamic_cast<VariableDecl *>(static_cast<ASTNode *>(info->ASTPtr))
          : nullptr;
  auto owner = declaration ? m_LocalVariableOwners.find(declaration)
                           : m_LocalVariableOwners.end();
  if (!declaration || owner == m_LocalVariableOwners.end() ||
      owner->second != CurrentFunction || declaration->ExpansionContext != 0) {
    completeBuildComparison();
    m_AuthorityFactsSession->noteExclusion(
        AuthorityExclusionReason::CapturedOrGeneratedBinding,
        std::move(receipt));
    return;
  }
  if (!CurrentFunction || CurrentFunction->TemplateOrigin ||
      !CurrentFunction->GenericParams.empty() ||
      CurrentFunction->ExpansionContext != 0) {
    completeBuildComparison();
    m_AuthorityFactsSession->noteExclusion(
        AuthorityExclusionReason::GenericOrASTClone, std::move(receipt));
    return;
  }
  auto sourceShape =
      std::dynamic_pointer_cast<ShapeType>(info->TypeObj->getSoulType());
  if (!sourceShape || !sourceShape->Decl) {
    completeBuildComparison();
    m_AuthorityFactsSession->noteExclusion(
        AuthorityExclusionReason::UnsupportedTypeCategory, std::move(receipt));
    return;
  }
  if (!sourceShape->GenericArgs.empty() ||
      !sourceShape->Decl->GenericParams.empty() ||
      sourceShape->Decl->InstantiationTemplate) {
    completeBuildComparison();
    m_AuthorityFactsSession->noteExclusion(
        AuthorityExclusionReason::GenericOrASTClone, std::move(receipt));
    return;
  }
  if (sourceShape->Decl->Loc.isValid()) {
    const auto sourceFile =
        DiagnosticEngine::SrcMgr->getFullSourceLoc(sourceShape->Decl->Loc)
            .FileName;
    const std::string sourcePath = sourceFile ? sourceFile : "";
    if (sourcePath.size() >= 4 &&
        sourcePath.compare(sourcePath.size() - 4, 4, ".tki") == 0) {
      completeBuildComparison();
      m_AuthorityFactsSession->noteExclusion(
          AuthorityExclusionReason::GlobalOrSourceHiddenBinding,
          std::move(receipt));
      return;
    }
  }

  auto ownerLocation = makeD3SourceLocation(CurrentFunction->Loc);
  auto declarationLocation = makeD3SourceLocation(declaration->Loc);
  auto ownerId = SemanticIdentityBuilder::declaration(
      ownerLocation.File, std::to_string(ownerLocation.Line) + ":" +
                              std::to_string(ownerLocation.Column) + ":" +
                              CurrentFunction->Name);
  auto declarationId = SemanticIdentityBuilder::declaration(
      declarationLocation.File, std::to_string(declarationLocation.Line) + ":" +
                                    std::to_string(declarationLocation.Column) +
                                    ":" + declaration->Name);
  if (!ownerId || !declarationId) {
    completeBuildComparison();
    m_AuthorityFactsSession->noteIndeterminate(
        AuthorityIndeterminateReason::IncompleteOwnerOrDeclarationIdentity,
        std::move(receipt));
    return;
  }
  auto root = SemanticIdentityBuilder::rootSymbol(
      ownerId.value(), declarationId.value().canonicalKey());
  auto typeId = authorityConcreteTypeId(info->TypeObj);
  if (!root || !typeId) {
    completeBuildComparison();
    m_AuthorityFactsSession->noteIndeterminate(
        typeId
            ? AuthorityIndeterminateReason::IncompleteOwnerOrDeclarationIdentity
            : AuthorityIndeterminateReason::MissingConcreteTypeId,
        std::move(receipt));
    return;
  }

  SymbolInfo *reverseInfo = nullptr;
  std::string reverseName;
  if (!CurrentScope->findSymbolByID(info->SymbolID, reverseInfo,
                                    &reverseName) ||
      reverseInfo != info || reverseInfo->ASTPtr != declaration ||
      reverseName != actualName ||
      &reverseInfo->ExactPlace != &info->ExactPlace ||
      m_LocalVariableOwners[declaration] != CurrentFunction) {
    completeBuildComparison();
    m_AuthorityFactsSession->noteError(
        AuthorityBuildError::StaleSymbolLookupWitness, std::move(receipt));
    return;
  }
  if (failFault(AuthorityFaultPoint::AfterPlaceReverseLookup))
    return;

  AuthorityPlaceFact place;
  place.Place = PlaceId(root.value());
  place.Lookup.SymbolID = info->SymbolID;
  place.Declaration = declarationId.value();
  place.Owner = ownerId.value();
  place.State =
      hasExactlyPlaceState(info->placeFact(), PlaceState::Never)
          ? PlaceState::Never
          : (hasExactlyPlaceState(info->placeFact(), PlaceState::Moved)
                 ? PlaceState::Moved
                 : PlaceState::Live);
  place.InitMask = info->InitMask;
  place.Type = *typeId;

  const CleanupClassFact *cleanupClass =
      m_AuthorityCleanupClassStore.lookup(*typeId);
  if (failFault(AuthorityFaultPoint::AfterCleanupClassLookup))
    return;
  if (!cleanupClass) {
    completeBuildComparison();
    m_AuthorityFactsSession->noteIndeterminate(
        AuthorityIndeterminateReason::MissingCleanupClass, std::move(receipt));
    return;
  }

  SourceCleanupFact cleanup;
  if (cleanupClass->Kind == CleanupClassKind::Indeterminate) {
    cleanup = SourceCleanupFact::indeterminate(
        AuthorityIndeterminateReason::CleanupClassColdOrIncomplete);
  } else if (cleanupClass->Kind == CleanupClassKind::NoCleanup) {
    cleanup = SourceCleanupFact::noCleanup(place.Place, place.Type);
  } else if (place.State != PlaceState::Live) {
    cleanup = SourceCleanupFact::indeterminate(
        AuthorityIndeterminateReason::PlaceNotLive);
  } else if (place.InitMask == 0) {
    cleanup = SourceCleanupFact::indeterminate(
        AuthorityIndeterminateReason::ZeroOrAmbiguousInitMask);
  } else {
    auto cleanupId =
        SemanticIdentityBuilder::cleanup(place.Place.root(), place.Type);
    if (!cleanupId) {
      completeBuildComparison();
      m_AuthorityFactsSession->noteError(
          AuthorityBuildError::DanglingCrossReference, std::move(receipt));
      return;
    }
    cleanup = SourceCleanupFact::armed(cleanupId.value(), place.Place,
                                       place.Type, place.InitMask);
  }
  if (failFault(AuthorityFaultPoint::AfterCleanupFactBuild))
    return;

  std::optional<RawLegacyCedePolicyInput> policy;
  auto shape =
      std::dynamic_pointer_cast<ShapeType>(info->TypeObj->getSoulType());
  if (shape) {
    std::string soul = Type::stripMorphology(shape->Name);
    if (size_t scope = soul.rfind("::"); scope != std::string::npos)
      soul = soul.substr(scope + 2);
    const bool borrowed = soul == "str" || soul == "bytes" || soul == "cstr" ||
                          soul == "ViewStrSplitIterator" ||
                          soul == "ViewStrLinesIterator";
    LegacyPolicyDropFact drop = LegacyPolicyDropFact::Indeterminate;
    if (cleanupClass->Kind == CleanupClassKind::OwnedWholeCleanup)
      drop = LegacyPolicyDropFact::HasDrop;
    else if (cleanupClass->Kind == CleanupClassKind::NoCleanup)
      drop = LegacyPolicyDropFact::NoDrop;
    policy.emplace(place.Type, soul,
                   borrowed ? LegacyPolicyTypeCategory::BorrowedView
                            : LegacyPolicyTypeCategory::Shape,
                   drop);
  }

  AuthorityFactRecord record;
  record.Key.FullExpressionRootNode = m_AuthorityFullExpression->RootNode;
  record.Key.FullExpression = m_AuthorityFullExpression->Identity;
  record.Key.ObservationNode = observationNode.value();
  record.Key.Observation = observation.value();
  record.Place = place;
  record.Cleanup = cleanup;
  record.LegacyPolicy = std::move(policy);
  completeBuildComparison();
  receipt.Record = record;
  receipt.RevisionSizeBefore = m_AuthorityFactsSession->revision()
                                   ? m_AuthorityFactsSession->revision()->size()
                                   : 0;
  auto publishBefore = captureAuthorityParentSentinel(actual);
  auto publishError =
      m_AuthorityFactsSession->publishRecord(record, receipt.File);
  auto publishAfter = captureAuthorityParentSentinel(actual);
  receipt.PublishDifferences =
      differingAuthorityParentFields(publishBefore, publishAfter);
  receipt.PublishParentUnchanged = receipt.PublishDifferences.empty();
  receipt.RevisionSizeAfter = m_AuthorityFactsSession->revision()
                                  ? m_AuthorityFactsSession->revision()->size()
                                  : 0;
  if (publishError != AuthorityBuildError::None) {
    receipt.Record.reset();
    m_AuthorityFactsSession->noteError(publishError, std::move(receipt));
    if (publishError == AuthorityBuildError::MalformedRevision)
      error(actual, DiagID::ERR_GENERIC_SEMA,
            "internal M1b.2a revision publication failure");
    return;
  }
  m_AuthorityFactsSession->appendReceipt(std::move(receipt));
}

CallTransferPlan Sema::buildShadowCallTransferPlan(
    ASTNode *callSite, Expr *argument,
    const std::shared_ptr<Type> &argumentType,
    const std::shared_ptr<Type> &destinationType, bool formalIsCeded,
    bool formalIsInit, bool actualIsInit, bool legacyCallerRuleApplied,
    bool legacyCedeExempt, CallTransferRoute route, bool isAsync,
    CallExecutionBoundary executionBoundary, unsigned argumentIndex,
    unsigned formalIndex, bool readOnlyTypes) {
  CallTransferPlan plan;
  plan.ArgumentIndex = argumentIndex;
  plan.FormalIndex = formalIndex;
  plan.Route = route;
  plan.FormalIsCeded = formalIsCeded;
  plan.FormalIsInit = formalIsInit;
  plan.ActualIsInit = actualIsInit;
  plan.ExplicitCede = dynamic_cast<CedeExpr *>(argument) != nullptr;
  plan.LegacyCallerRuleApplied = legacyCallerRuleApplied;
  plan.LegacyCedeExempt = formalIsCeded && legacyCedeExempt;
  plan.LegacyMissingCede = legacyCallerRuleApplied && formalIsCeded &&
                           !plan.ExplicitCede && !plan.LegacyCedeExempt;
  plan.IsAsync = isAsync;

  const bool startBoundary = callSite && callSite == m_StartBoundaryRoot;
  const bool threadBoundary =
      executionBoundary == CallExecutionBoundary::ThreadHandoff ||
      executionBoundary == CallExecutionBoundary::StartAndThreadHandoff;
  if (startBoundary && threadBoundary)
    plan.ExecutionBoundary = CallExecutionBoundary::StartAndThreadHandoff;
  else if (startBoundary)
    plan.ExecutionBoundary = CallExecutionBoundary::StartHandoff;
  else if (threadBoundary)
    plan.ExecutionBoundary = CallExecutionBoundary::ThreadHandoff;

  plan.ValueCategory =
      classifyShadowCallValueCategory(argument, plan.SourcePlace);
  if (formalIsInit)
    plan.ValueCategory = plan.ValueCategory == CallValueCategory::Place
                             ? CallValueCategory::InitStorage
                             : CallValueCategory::Indeterminate;
  if (plan.SourcePlace) {
    plan.ReferentPath = canonicalizeAccessPath(plan.SourcePlace);
    SymbolInfo *sourceInfo = nullptr;
    if (plan.SourcePlace.RootID != 0)
      CurrentScope->findSymbolByID(plan.SourcePlace.RootID, sourceInfo);
    if (sourceInfo) {
      if (!plan.SourcePlace.Projections.empty()) {
        const auto &proj = plan.SourcePlace.Projections.front();
        if (proj.Kind == AccessProjectionKind::Field && sourceInfo->FieldDependencySet.count(proj.Name)) {
          const auto &deps = sourceInfo->FieldDependencySet[proj.Name];
          plan.DependencyPaths.assign(deps.begin(), deps.end());
        } else {
          auto projType = argumentType ? (readOnlyTypes ? resolveExplicitCedeStage0TypeReadOnly(argumentType) : resolveType(argumentType, false)) : nullptr;
          if (projType && !projType->isReference() && !projType->isRawPointer() &&
              queryExplicitCedeStage0OwnershipReadOnly(projType) != ValueOwnership::BorrowedView &&
              !hasBorrowedValueFields(projType)) {
            plan.DependencyPaths.clear();
          } else {
            plan.DependencyPaths.assign(sourceInfo->LifeDependencySet.begin(),
                                        sourceInfo->LifeDependencySet.end());
          }
        }
      } else {
        plan.DependencyPaths.assign(sourceInfo->LifeDependencySet.begin(),
                                    sourceInfo->LifeDependencySet.end());
      }
      if (sourceInfo->BorrowedPath) {
        AccessPath referent = canonicalizeAccessPath(sourceInfo->BorrowedPath);
        referent.Projections.insert(referent.Projections.end(),
                                    plan.SourcePlace.Projections.begin(),
                                    plan.SourcePlace.Projections.end());
        plan.ReferentPath = canonicalizeAccessPath(referent);
      }
    }
  }

  if (plan.ValueCategory == CallValueCategory::Indeterminate) {
    plan.Transfer = CallTransferDisposition::Reject;
    plan.Source = CallSourceDisposition::NoStateChange;
    plan.Dependency = CallDependencyDisposition::Indeterminate;
    plan.PlaceEligibility = CallPlaceEligibility::Reject;
    plan.Drop = CallDropDisposition::NoStateChange;
    return plan;
  }

  auto type =
      argumentType
          ? (readOnlyTypes ? resolveExplicitCedeStage0TypeReadOnly(argumentType)
                           : resolveType(argumentType, false))
          : nullptr;
  if (type && type->isNullType() && destinationType)
    type = readOnlyTypes
               ? resolveExplicitCedeStage0TypeReadOnly(destinationType)
               : resolveType(destinationType, false);
  if (!type || type->isUnknown()) {
    plan.Transfer = CallTransferDisposition::Reject;
    plan.Source = CallSourceDisposition::NoStateChange;
    plan.Dependency = CallDependencyDisposition::Indeterminate;
    plan.PlaceEligibility = CallPlaceEligibility::Reject;
    plan.Drop = CallDropDisposition::NoStateChange;
    return plan;
  }

  auto carrierPayload = shadowCarrierPayload(type);
  if (!carrierPayload || carrierPayload->isUnknown()) {
    plan.Transfer = CallTransferDisposition::Reject;
    plan.Source = CallSourceDisposition::NoStateChange;
    plan.Dependency = CallDependencyDisposition::Indeterminate;
    plan.PlaceEligibility = CallPlaceEligibility::Reject;
    plan.Drop = CallDropDisposition::NoStateChange;
    return plan;
  }

  std::string soul = Type::stripMorphology(carrierPayload->getSoulName());
  if (size_t scope = soul.rfind("::"); scope != std::string::npos)
    soul = soul.substr(scope + 2);
  const bool rawView = soul == "cstr";
  const bool borrowedView =
      carrierPayload->isReference() || soul == "str" || soul == "bytes" ||
      soul == "ViewStrSplitIterator" ||
      soul == "ViewStrLinesIterator";
  if (carrierPayload->isRawPointer() || rawView)
    plan.Dependency = CallDependencyDisposition::RawUnsafe;
  else if (borrowedView)
    plan.Dependency = CallDependencyDisposition::Borrowed;
  else if (carrierPayload->isShape() || carrierPayload->isSmartPointer() ||
           carrierPayload->isArray() || carrierPayload->isDynFn())
    plan.Dependency = CallDependencyDisposition::Unclassified;
  else
    plan.Dependency = CallDependencyDisposition::None;

  const std::optional<ValueOwnership> ownership =
      readOnlyTypes ? queryExplicitCedeStage0OwnershipReadOnly(type)
                    : std::optional<ValueOwnership>(type->valueOwnership(this));
  if (!ownership) {
    plan.Transfer = CallTransferDisposition::Reject;
    plan.Source = CallSourceDisposition::NoStateChange;
    plan.Dependency = CallDependencyDisposition::Indeterminate;
    plan.PlaceEligibility = CallPlaceEligibility::Reject;
    plan.Drop = CallDropDisposition::NoStateChange;
    return plan;
  }
  const bool carriesLiability = *ownership == ValueOwnership::Owned ||
                                *ownership == ValueOwnership::SharedHandle;

  if (formalIsInit) {
    plan.Transfer = CallTransferDisposition::InitStorage;
    plan.Source = CallSourceDisposition::KeepLive;
    plan.PlaceEligibility = CallPlaceEligibility::PendingValidation;
    plan.Drop = carriesLiability
                    ? CallDropDisposition::DestinationAssumesLiability
                    : CallDropDisposition::NoLiability;
    return plan;
  }

  if (!formalIsCeded) {
    if (plan.ExplicitCede) {
      plan.Transfer = CallTransferDisposition::Reject;
      plan.Source = CallSourceDisposition::NoStateChange;
      plan.PlaceEligibility = CallPlaceEligibility::NotApplicable;
      plan.Drop = CallDropDisposition::NoStateChange;
      return plan;
    }
    auto formal =
        destinationType
            ? (readOnlyTypes
                   ? resolveExplicitCedeStage0TypeReadOnly(destinationType)
                   : resolveType(destinationType, false))
            : type;
    auto formalPayload = shadowCarrierPayload(formal);
    if (carriesLiability ||
        (formalPayload &&
         (formalPayload->isShape() || formalPayload->isSmartPointer() ||
          formalPayload->isArray()))) {
      plan.Transfer = CallTransferDisposition::BorrowCapture;
      plan.Drop = carriesLiability
                      ? CallDropDisposition::SourceRetainsLiability
                      : CallDropDisposition::NoLiability;
    } else if (carrierPayload->isRawPointer() ||
               carrierPayload->isReference() ||
               carrierPayload->isFunction() || carrierPayload->isDynFn()) {
      plan.Transfer = CallTransferDisposition::CopyIdentity;
      plan.Drop = CallDropDisposition::NoLiability;
    } else {
      plan.Transfer = CallTransferDisposition::CopyValue;
      plan.Drop = CallDropDisposition::NoLiability;
    }
    plan.Source = CallSourceDisposition::KeepLive;
    plan.PlaceEligibility = CallPlaceEligibility::NotApplicable;
    return plan;
  }

  if (plan.ValueCategory == CallValueCategory::Temporary) {
    plan.Transfer = CallTransferDisposition::ConsumeTemporary;
    plan.Source = CallSourceDisposition::NoSourcePlace;
    plan.PlaceEligibility = CallPlaceEligibility::NotApplicable;
    plan.Drop = carriesLiability
                    ? CallDropDisposition::DestinationAssumesLiability
                    : CallDropDisposition::NoLiability;
    return plan;
  }

  if (borrowedView || carrierPayload->isRawPointer() ||
      carrierPayload->isFunction() || carrierPayload->isDynFn()) {
    plan.Transfer = CallTransferDisposition::CopyIdentity;
    plan.Source = plan.ExplicitCede
                      ? CallSourceDisposition::InvalidatePlace
                      : CallSourceDisposition::KeepLive;
    plan.Drop = CallDropDisposition::NoLiability;
  } else if (readOnlyTypes ? queryExplicitCedeStage0CopyProof(carrierPayload) ==
                                 TransferCopyProof::ProvenCopy
                           : proveSlice4CopyType(carrierPayload)) {
    plan.Transfer = CallTransferDisposition::CopyValue;
    plan.Source = plan.ExplicitCede
                      ? CallSourceDisposition::InvalidatePlace
                      : CallSourceDisposition::KeepLive;
    plan.Drop = CallDropDisposition::NoLiability;
  } else if (carrierPayload->isSharedPtr()) {
    plan.Transfer = CallTransferDisposition::TransferShared;
    plan.Source = CallSourceDisposition::InvalidatePlace;
    plan.Drop = CallDropDisposition::DestinationAssumesLiability;
  } else {
    plan.Transfer = CallTransferDisposition::MoveOwned;
    plan.Source = CallSourceDisposition::InvalidatePlace;
    plan.Drop = carriesLiability
                    ? CallDropDisposition::DestinationAssumesLiability
                    : CallDropDisposition::NoLiability;
  }
  plan.PlaceEligibility =
      plan.Source == CallSourceDisposition::InvalidatePlace
          ? CallPlaceEligibility::PendingValidation
          : CallPlaceEligibility::NotApplicable;
  return plan;
}

ExplicitCedePreparedFacts Sema::buildExplicitCedeStage0ActualFacts(
    Expr *argument, const std::shared_ptr<Type> &argumentType,
    const CallTransferPlan &legacyShadowPlan,
    const AnalysisState *snapshotState, uint64_t snapshotRevision,
    bool readOnlyTypes, bool usePreparedReturnReferent) {
  ExplicitCedePreparedFacts facts;
  facts.SnapshotRevision = snapshotRevision;
  auto actual =
      argumentType
          ? (readOnlyTypes ? resolveExplicitCedeStage0TypeReadOnly(argumentType)
                           : resolveType(argumentType, false))
          : nullptr;
  auto actualPayload = shadowCarrierPayload(actual);
  facts.ActualTypeKey =
      actual && !actual->isUnknown() ? actual->toString() : std::string{};
  facts.SurfaceSpelling = legacyShadowPlan.ExplicitCede
                              ? TransferSurfaceSpelling::ExplicitCede
                              : TransferSurfaceSpelling::Bare;
  facts.SyntaxPurpose = legacyShadowPlan.ExplicitCede
                            ? CedeSyntaxPurpose::SourceInvalidation
                            : CedeSyntaxPurpose::None;
  facts.SourceCategory =
      legacyShadowPlan.ValueCategory == CallValueCategory::Place ||
              legacyShadowPlan.ValueCategory == CallValueCategory::InitStorage
          ? TransferSourceCategory::NamedSourcePlace
          : (legacyShadowPlan.ValueCategory == CallValueCategory::Temporary
                 ? TransferSourceCategory::NoSourcePlace
                 : TransferSourceCategory::Indeterminate);
  facts.Origin =
      legacyShadowPlan.ExplicitCede ||
              facts.SourceCategory != TransferSourceCategory::NoSourcePlace
          ? TransferPlanOrigin::UserSource
          : TransferPlanOrigin::CompilerSynthetic;

  SymbolInfo *sourceInfo = nullptr;
  Scope *sourceScope = nullptr;
  std::string actualSourceName;
  if (legacyShadowPlan.SourcePlace.RootID != 0)
    CurrentScope->findSymbolByID(legacyShadowPlan.SourcePlace.RootID,
                                 sourceInfo);
  if (!legacyShadowPlan.SourcePlace.RootName.empty())
    CurrentScope->findVariableWithDerefScope(
        legacyShadowPlan.SourcePlace.RootName, sourceInfo, actualSourceName,
        sourceScope);
  const bool sourceIsLocal = sourceInfo && sourceInfo->IsDeclaredVariable &&
                             sourceScope && sourceScope->Depth > 0;
  const bool sourceCarriesCedeContract =
      (sourceInfo && sourceInfo->IsCeded) || (actual && actual->IsCede);
  const bool sourceHasTransferBinding =
      sourceIsLocal || sourceCarriesCedeContract;
  AccessPath identityPath = legacyShadowPlan.SourcePlace;
  if (!identityPath.RootLoc.isValid() && sourceInfo)
    identityPath.RootLoc = sourceInfo->DeclLoc;
  if (!identityPath.RootLoc.isValid() && sourceInfo && sourceInfo->ASTPtr)
    identityPath.RootLoc =
        static_cast<ASTNode *>(sourceInfo->ASTPtr)->Loc;
  if (!identityPath.RootLoc.isValid() && readOnlyTypes && sourceInfo &&
      sourceInfo->IsPlaceAlias && argument && argument->Loc.isValid())
    identityPath.RootLoc = argument->Loc;
  if (!identityPath.RootLoc.isValid() && !identityPath.RootName.empty())
    identityPath.RootLoc = findPathDeclaration(identityPath.RootName);
  std::string moduleOrigin;
  if (identityPath.RootLoc.isValid()) {
    if (ModuleScope *module = getLexicalModule(identityPath.RootLoc);
        module && !module->ShadowCrateId.empty() &&
        !module->ShadowLogicalModulePath.empty()) {
      moduleOrigin = "crate:" + module->ShadowCrateId +
                     ";module:" + module->ShadowLogicalModulePath;
    }
    if (moduleOrigin.empty())
      moduleOrigin = stage0FallbackModuleOrigin(identityPath.RootLoc);
    if (moduleOrigin.empty() && readOnlyTypes)
      moduleOrigin = "crate:external;module:source";
    if (!readOnlyTypes && CurrentFunction) {
      auto specialization = InstantiationSemanticKeys.find(CurrentFunction);
      if (specialization != InstantiationSemanticKeys.end())
        moduleOrigin = specialization->second;
    }
  }
  facts.SourcePlace = stage0PlaceIdentity(identityPath, moduleOrigin);

  auto stableIdentityFor = [&](AccessPath path) -> std::optional<PlaceId> {
    if (!path)
      return std::nullopt;
    if (!path.RootLoc.isValid() && !path.RootName.empty())
      path.RootLoc = findPathDeclaration(path.RootName);
    std::string origin;
    if (path.RootLoc.isValid()) {
      if (ModuleScope *module = getLexicalModule(path.RootLoc);
          module && !module->ShadowCrateId.empty() &&
          !module->ShadowLogicalModulePath.empty()) {
        origin = "crate:" + module->ShadowCrateId +
                 ";module:" + module->ShadowLogicalModulePath;
      }
      if (origin.empty())
        origin = stage0FallbackModuleOrigin(path.RootLoc);
      if (origin.empty() && readOnlyTypes)
        origin = "crate:external;module:source";
      if (!readOnlyTypes && CurrentFunction) {
        auto specialization = InstantiationSemanticKeys.find(CurrentFunction);
        if (specialization != InstantiationSemanticKeys.end())
          origin = specialization->second;
      }
    }
    return stage0PlaceIdentity(path, origin);
  };
  facts.ReferentPlace = stableIdentityFor(legacyShadowPlan.ReferentPath);
  bool dependencyRootsComplete = true;
  for (const auto &dependencyPath : legacyShadowPlan.DependencyPaths) {
    auto dependency = stableIdentityFor(makeAccessPath(dependencyPath));
    if (!dependency) {
      dependencyRootsComplete = false;
      continue;
    }
    facts.DependencyRoots.push_back(dependency->root());
  }
  if (sourceInfo && !sourceInfo->LifeDependencySet.empty()) {
    bool inheritLifeDependencies = identityPath.Projections.empty();
    if (!inheritLifeDependencies) {
      const auto &proj = identityPath.Projections.front();
      if (proj.Kind == AccessProjectionKind::Field && sourceInfo->FieldDependencySet.count(proj.Name)) {
        for (const auto &dependencyPath : sourceInfo->FieldDependencySet[proj.Name]) {
          auto dependency = stableIdentityFor(makeAccessPath(dependencyPath));
          if (!dependency) {
            dependencyRootsComplete = false;
            continue;
          }
          const auto root = dependency->root();
          if (std::find(facts.DependencyRoots.begin(), facts.DependencyRoots.end(),
                        root) == facts.DependencyRoots.end())
            facts.DependencyRoots.push_back(root);
        }
      } else if (actual && (actual->isReference() || actual->isRawPointer() ||
                 queryExplicitCedeStage0OwnershipReadOnly(actual) == ValueOwnership::BorrowedView ||
                 hasBorrowedValueFields(actual))) {
        inheritLifeDependencies = true;
      }
    }
    if (inheritLifeDependencies) {
      for (const auto &dependencyPath : sourceInfo->LifeDependencySet) {
        auto dependency = stableIdentityFor(makeAccessPath(dependencyPath));
        if (!dependency) {
          dependencyRootsComplete = false;
          continue;
        }
        const auto root = dependency->root();
        if (std::find(facts.DependencyRoots.begin(), facts.DependencyRoots.end(),
                      root) == facts.DependencyRoots.end())
          facts.DependencyRoots.push_back(root);
      }
    }
  }
  switch (legacyShadowPlan.Dependency) {
  case CallDependencyDisposition::None:
    facts.Dependency = TransferDependencyKind::None;
    facts.ReferentPlace.reset();
    facts.DependencyRoots.clear();
    facts.DependencyFactsComplete = true;
    break;
  case CallDependencyDisposition::Borrowed:
    facts.Dependency = TransferDependencyKind::Borrowed;
    if (facts.ReferentPlace && facts.DependencyRoots.empty())
      facts.DependencyRoots.push_back(facts.ReferentPlace->root());
    facts.DependencyFactsComplete =
        facts.ReferentPlace && !facts.DependencyRoots.empty() &&
        dependencyRootsComplete;
    break;
  case CallDependencyDisposition::RawUnsafe:
    facts.Dependency = TransferDependencyKind::RawUnsafe;
    facts.DependencyFactsComplete = true;
    break;
  case CallDependencyDisposition::Unclassified:
    facts.Dependency = TransferDependencyKind::Structural;
    facts.DependencyFactsComplete = false;
    break;
  case CallDependencyDisposition::Indeterminate:
    facts.Dependency = TransferDependencyKind::Indeterminate;
    facts.DependencyFactsComplete = false;
    break;
  }

  Expr *surface = stage0SurfaceSource(argument);
  facts.MorphicSource =
      (surface && surface->IsMorphicExempt) ||
      (sourceInfo && sourceInfo->IsMorphicExempt);
  if (dynamic_cast<AddressOfExpr *>(surface) ||
      isMemberReferenceConstruction(surface)) {
    facts.SourceView = TransferSourceView::ReferenceConstruction;
  } else if (auto *unary = dynamic_cast<UnaryExpr *>(surface)) {
    if (unary->Op == TokenType::Caret)
      facts.SourceView = TransferSourceView::UniqueHandle;
    else if (unary->Op == TokenType::Tilde)
      facts.SourceView = TransferSourceView::SharedHandle;
    else if (unary->Op == TokenType::Star)
      facts.SourceView = TransferSourceView::RawHandle;
    else if (unary->Op == TokenType::Ampersand)
      facts.SourceView = TransferSourceView::ReferenceConstruction;
    else
      facts.SourceView = TransferSourceView::Indeterminate;
  } else if (sourceInfo && (sourceInfo->IsUnique() || sourceInfo->IsShared()) &&
             !(surface && surface->IsMorphicExempt) &&
             !sourceInfo->IsMorphicExempt) {
    facts.SourceView = TransferSourceView::DereferencedOwningPayload;
  } else if (actualPayload &&
             (actualPayload->isFunction() || actualPayload->isDynFn())) {
    facts.SourceView = TransferSourceView::CallableIdentity;
  } else if (facts.SourceCategory != TransferSourceCategory::Indeterminate) {
    const auto morphology = stage0Morphology(actual);
    if (morphology == TransferFormalMorphology::UniqueHandle)
      facts.SourceView = TransferSourceView::UniqueHandle;
    else if (morphology == TransferFormalMorphology::SharedHandle)
      facts.SourceView = TransferSourceView::SharedHandle;
    else if (morphology == TransferFormalMorphology::RawHandle)
      facts.SourceView = TransferSourceView::RawHandle;
    else if (morphology == TransferFormalMorphology::Reference)
      facts.SourceView =
          facts.SourceCategory == TransferSourceCategory::NoSourcePlace
              ? TransferSourceView::ReferenceConstruction
              : TransferSourceView::DirectValue;
    else
      facts.SourceView = TransferSourceView::DirectValue;
  }
  if (facts.SourceView == TransferSourceView::RawHandle &&
      !identityPath.Projections.empty() &&
      identityPath.Projections.back().Kind ==
          AccessProjectionKind::Dereference) {
    identityPath.Projections.pop_back();
    facts.SourcePlace = stage0PlaceIdentity(identityPath, moduleOrigin);
  }

  Expr *borrowTarget = nullptr;
  if (auto *address = dynamic_cast<AddressOfExpr *>(surface))
    borrowTarget = address->Expression.get();
  else if (auto *unary = dynamic_cast<UnaryExpr *>(surface);
           unary && unary->Op == TokenType::Ampersand)
    borrowTarget = unary->RHS.get();
  else if (isMemberReferenceConstruction(surface))
    borrowTarget = surface;
  if (borrowTarget) {
    // The return collector can already have resolved a checked reference
    // initializer to its target storage. Do not replace it with the local
    // alias slot. Other destinations keep their frozen fact-provider path.
    const bool preparedReturnTarget =
        usePreparedReturnReferent && legacyShadowPlan.ReferentPath;
    AccessPath referent = preparedReturnTarget
        ? legacyShadowPlan.ReferentPath
        : canonicalizeAccessPath(makeAccessPath(borrowTarget));
    facts.ReferentPlace = stableIdentityFor(referent);
    if (!preparedReturnTarget) {
      facts.DependencyRoots.clear();
      if (facts.ReferentPlace)
        facts.DependencyRoots.push_back(facts.ReferentPlace->root());
    }
    facts.Dependency = TransferDependencyKind::Borrowed;
    facts.DependencyFactsComplete =
        facts.ReferentPlace && !facts.DependencyRoots.empty() &&
        (!preparedReturnTarget || dependencyRootsComplete);
  }

  const std::optional<ValueOwnership> actualOwnership =
      actual
          ? (readOnlyTypes
                 ? queryExplicitCedeStage0OwnershipReadOnly(actual)
                 : std::optional<ValueOwnership>(actual->valueOwnership(this)))
          : std::nullopt;

  if (facts.SourceView == TransferSourceView::UniqueHandle)
    facts.Ownership = TransferOwnershipKind::UniqueOwner;
  else if (facts.SourceView == TransferSourceView::SharedHandle)
    facts.Ownership = TransferOwnershipKind::SharedOwner;
  else if (facts.SourceView == TransferSourceView::RawHandle)
    facts.Ownership = TransferOwnershipKind::RawIdentity;
  else if (facts.SourceView == TransferSourceView::ReferenceConstruction)
    facts.Ownership = TransferOwnershipKind::BorrowedView;
  else if (facts.SourceView == TransferSourceView::CallableIdentity)
    facts.Ownership = actual && actual->IsCede
                          ? TransferOwnershipKind::OwnedCallable
                          : TransferOwnershipKind::CallableIdentity;
  else if (actualOwnership) {
    switch (*actualOwnership) {
    case ValueOwnership::Trivial:
      facts.Ownership = TransferOwnershipKind::PlainValue;
      break;
    case ValueOwnership::BorrowedView:
      facts.Ownership = TransferOwnershipKind::BorrowedView;
      break;
    case ValueOwnership::SharedHandle:
      facts.Ownership = TransferOwnershipKind::SharedOwner;
      break;
    case ValueOwnership::Owned:
      facts.Ownership = TransferOwnershipKind::OwnedValue;
      break;
    }
  }

  facts.CopyProof = queryExplicitCedeStage0CopyProof(actualPayload);
  if (facts.CopyProof == TransferCopyProof::Indeterminate &&
      (facts.Ownership == TransferOwnershipKind::OwnedValue ||
       facts.Ownership == TransferOwnershipKind::UniqueOwner ||
       facts.Ownership == TransferOwnershipKind::SharedOwner ||
       facts.Ownership == TransferOwnershipKind::OwnedCallable))
    facts.CopyProof = TransferCopyProof::ProvenNonCopy;
  std::set<const ShapeDecl *> dependencyProofStack;
  std::function<bool(const std::shared_ptr<Type> &)> isDependencyFree =
      [&](const std::shared_ptr<Type> &candidate) -> bool {
    auto resolved =
        candidate
            ? (readOnlyTypes ? resolveExplicitCedeStage0TypeReadOnly(candidate)
                             : resolveType(candidate, false))
            : nullptr;
    if (hasCanonicalOwningStringStorage(resolved))
      return true;
    if (!resolved || resolved->isUnknown() || resolved->isRawPointer() ||
        resolved->isReference() || resolved->isFunction() ||
        resolved->isDynFn())
      return false;
    if (isNominalScalarReadOnly(resolved))
      return true;
    if (resolved->isUniquePtr() || resolved->isSharedPtr())
      return isDependencyFree(resolved->getPointeeType());
    if (resolved->isArray())
      return isDependencyFree(resolved->getArrayElementType());
    if (!resolved->isShape())
      return true;
    auto shape = std::dynamic_pointer_cast<ShapeType>(resolved->getSoulType());
    ShapeDecl *declaration = shape ? shape->Decl : nullptr;
    if (!declaration) {
      auto found = ShapeMap.find(resolved->getSoulName());
      if (found != ShapeMap.end())
        declaration = found->second;
    }
    if (!declaration || !dependencyProofStack.insert(declaration).second)
      return false;
    const bool result =
        std::all_of(declaration->Members.begin(), declaration->Members.end(),
                    [&](const ShapeMember &member) {
                      return isDependencyFree(Sema::getPhysicalType(member));
                    });
    dependencyProofStack.erase(declaration);
    return result;
  };
  if (facts.Dependency == TransferDependencyKind::Structural &&
      facts.SourceView == TransferSourceView::DereferencedOwningPayload &&
      facts.ReferentPlace) {
    if (facts.DependencyRoots.empty())
      facts.DependencyRoots.push_back(facts.ReferentPlace->root());
    facts.DependencyFactsComplete = true;
  } else if (facts.Dependency == TransferDependencyKind::Structural &&
             !facts.DependencyRoots.empty()) {
    facts.DependencyFactsComplete = dependencyRootsComplete;
  } else if (facts.Dependency == TransferDependencyKind::Structural &&
             facts.CopyProof == TransferCopyProof::ProvenCopy &&
             facts.DependencyRoots.empty()) {
    facts.Dependency = TransferDependencyKind::None;
    facts.ReferentPlace.reset();
    facts.DependencyFactsComplete = true;
  } else if (facts.Dependency == TransferDependencyKind::Structural &&
             facts.DependencyRoots.empty() && isDependencyFree(actualPayload)) {
    facts.Dependency = TransferDependencyKind::None;
    facts.ReferentPlace.reset();
    facts.DependencyFactsComplete = true;
  }
  if (facts.Dependency == TransferDependencyKind::Structural &&
      facts.SourceCategory == TransferSourceCategory::NoSourcePlace) {
    if (auto *init = dynamic_cast<InitStructExpr *>(surface)) {
      auto shapeType = std::dynamic_pointer_cast<ShapeType>(
          actualPayload ? actualPayload->getSoulType() : nullptr);
      ShapeDecl *shape = shapeType ? shapeType->Decl : nullptr;
      bool independentlyOwned = shape && shape->Name == init->ShapeName;
      if (independentlyOwned) {
        for (const auto &member : shape->Members) {
          auto memberType = Sema::getPhysicalType(member);
          if (memberType && (memberType->isFunction() || memberType->isDynFn()) &&
              getCallableReceiverMode(*memberType) == CallableReceiverMode::Consuming) {
            auto initializer = std::find_if(init->Members.begin(), init->Members.end(),
                [&](const auto &field) { return Type::stripMorphology(field.first) ==
                                               Type::stripMorphology(member.Name); });
            auto *value = initializer == init->Members.end() ? nullptr
                : dynamic_cast<VariableExpr *>(stage0SurfaceSource(initializer->second.get()));
            SymbolInfo *binding = nullptr;
            std::string name;
            if (!value || !CurrentScope->findVariableWithDeref(value->Name, binding, name) ||
                !binding || binding->IsPlaceAlias || binding->HasBeenMutated ||
                !snapshotState || !binding->TypeObj || !binding->TypeObj->equals(*memberType)) {
              independentlyOwned = false;
              break;
            }
            // Consuming is NonCopy, not "unknown environment". Reuse the
            // stable binding's entry-snapshot facts, never a Copy bit or a
            // replacement environment observed after another field evaluated.
            auto found = snapshotState->CallableEnvironments.find(binding->SymbolID);
            if (found == snapshotState->CallableEnvironments.end() ||
                !found->second.Complete || !found->second.Referents.empty() ||
                !found->second.LocalBounds.empty() || !found->second.NativeOwners.empty()) {
              independentlyOwned = false;
              break;
            }
            continue;
          }
          if (!memberType || memberType->isRawPointer() ||
              memberType->isReference() ||
              queryExplicitCedeStage0CopyProof(memberType) !=
                  TransferCopyProof::ProvenCopy) {
            independentlyOwned = false;
            break;
          }
        }
      }
      if (independentlyOwned) {
        facts.Dependency = TransferDependencyKind::None;
        facts.ReferentPlace.reset();
        facts.DependencyRoots.clear();
        facts.DependencyFactsComplete = true;
      }
    }
  }
  if (facts.SourceCategory == TransferSourceCategory::NamedSourcePlace) {
    facts.TemporaryEligibility = TransferTemporaryEligibility::Ineligible;
  } else if (facts.SourceCategory == TransferSourceCategory::NoSourcePlace) {
    facts.TemporaryEligibility =
        facts.DependencyFactsComplete &&
                facts.Dependency == TransferDependencyKind::None &&
                !facts.ReferentPlace && facts.DependencyRoots.empty() &&
                (facts.Ownership == TransferOwnershipKind::OwnedValue ||
                 (facts.Ownership == TransferOwnershipKind::PlainValue &&
                  facts.CopyProof == TransferCopyProof::ProvenNonCopy) ||
                 facts.Ownership == TransferOwnershipKind::UniqueOwner ||
                 facts.Ownership == TransferOwnershipKind::SharedOwner ||
                 facts.Ownership == TransferOwnershipKind::OwnedCallable)
            ? TransferTemporaryEligibility::Eligible
            : TransferTemporaryEligibility::Ineligible;
  }
  const AccessCapability actualCapability =
      readOnlyTypes ? queryExplicitCedeStage0AccessCapabilityReadOnly(argument)
                    : getAccessCapability(argument, true);
  facts.ActualCapabilities.Complete = argument != nullptr;
  facts.ActualCapabilities.HandleRebindable =
      actualCapability.HandleRebindable;
  facts.ActualCapabilities.PayloadWritable = actualCapability.PayloadWritable;

  if (facts.SourceCategory == TransferSourceCategory::Indeterminate) {
    facts.Eligibility = TransferEligibility::Indeterminate;
  } else if (facts.SourceCategory == TransferSourceCategory::NoSourcePlace) {
    facts.Eligibility = TransferEligibility::Eligible;
  } else if (!facts.SourcePlace || !sourceInfo) {
    facts.Eligibility = TransferEligibility::Indeterminate;
  } else if (!sourceHasTransferBinding || sourceInfo->IsPlaceAlias) {
    facts.Eligibility = TransferEligibility::Ineligible;
  } else if (identityPath.Projections.empty()) {
    facts.Eligibility = TransferEligibility::Eligible;
  } else {
    facts.Eligibility = TransferEligibility::Ineligible;
    const auto &projections = identityPath.Projections;
    if (projections.size() == 1 && sourceInfo->partialMovePlan().isAdmitted()) {
      const auto &projection = projections.front();
      if (projection.Kind == AccessProjectionKind::ConstantIndex &&
          sourceInfo->partialMovePlan().admits(
              PartialMoveProjectionKind::FixedArrayElement,
              projection.Index)) {
        facts.Eligibility = TransferEligibility::Eligible;
      } else if (projection.Kind == AccessProjectionKind::Field &&
                 sourceInfo->TypeObj && sourceInfo->TypeObj->isShape()) {
        auto shape = std::dynamic_pointer_cast<ShapeType>(sourceInfo->TypeObj);
        if (shape && shape->Decl) {
          for (size_t index = 0; index < shape->Decl->Members.size(); ++index) {
            if (stripMemberAccessMarkers(shape->Decl->Members[index].Name) ==
                    stripMemberAccessMarkers(projection.Name) &&
                sourceInfo->partialMovePlan().admits(
                    PartialMoveProjectionKind::DirectField, index)) {
              facts.Eligibility = TransferEligibility::Eligible;
              break;
            }
          }
        }
      }
    }
  }

  auto classifyPlaceFact = [](PlaceStateFact place) {
    if (place.isExactly(PlaceState::Live))
      return TransferSourceLiveness::Live;
    if (place.isExactly(PlaceState::Moved))
      return TransferSourceLiveness::Moved;
    if (place.isExactly(PlaceState::Never))
      return TransferSourceLiveness::Uninitialized;
    return place.empty() ? TransferSourceLiveness::Indeterminate
                         : TransferSourceLiveness::PartiallyLive;
  };
  if (facts.SourceCategory == TransferSourceCategory::NoSourcePlace) {
    facts.SourceLiveness = TransferSourceLiveness::None;
    facts.SourceLivenessComplete = true;
    facts.InitMaskComplete = true;
    facts.CleanupMaskComplete = true;
    facts.ObligationFactsComplete = true;
  } else if (facts.SourceCategory ==
                 TransferSourceCategory::NamedSourcePlace &&
             snapshotState && sourceInfo) {
    const std::string snapshotName =
        !actualSourceName.empty() ? actualSourceName : identityPath.RootName;
    auto moved = snapshotState->Moved.find(snapshotName);
    auto initMask = snapshotState->InitMasks.find(snapshotName);
    auto exact = snapshotState->ExactPlaces.find(snapshotName);
    facts.InitMaskComplete = initMask != snapshotState->InitMasks.end();
    if (facts.InitMaskComplete)
      facts.InitMask = initMask->second;
    facts.CleanupMaskComplete = facts.InitMaskComplete;
    if (facts.CleanupMaskComplete)
      facts.CleanupMask = facts.InitMask;
    if (moved != snapshotState->Moved.end() && moved->second) {
      facts.SourceLiveness = TransferSourceLiveness::Moved;
      facts.SourceLivenessComplete = true;
    } else if (exact != snapshotState->ExactPlaces.end()) {
      PlaceStateFact sourceFact = exact->second.whole();
      if (!identityPath.Projections.empty() &&
          identityPath.Projections.size() == 1) {
        const auto &projection = identityPath.Projections.front();
        if (projection.Kind == AccessProjectionKind::ConstantIndex) {
          sourceFact = exact->second.projectionFact(
              PartialMoveProjectionKind::FixedArrayElement,
              projection.Index);
        } else if (projection.Kind == AccessProjectionKind::Field &&
                   sourceInfo->TypeObj && sourceInfo->TypeObj->isShape()) {
          auto shape =
              std::dynamic_pointer_cast<ShapeType>(sourceInfo->TypeObj);
          sourceFact = PlaceStateFact::bottom();
          if (shape && shape->Decl) {
            for (size_t index = 0; index < shape->Decl->Members.size();
                 ++index) {
              if (stripMemberAccessMarkers(shape->Decl->Members[index].Name) ==
                  stripMemberAccessMarkers(projection.Name)) {
                sourceFact = exact->second.projectionFact(
                    PartialMoveProjectionKind::DirectField, index);
                break;
              }
            }
          }
        }
      }
      // A missing projection ledger entry means this root has never been
      // partially moved; inherit the root fact.  It must not make a harmless
      // Copy/identity read of `self.field` indeterminate.
      if (sourceFact.empty())
        sourceFact = exact->second.whole();
      facts.SourceLiveness = classifyPlaceFact(sourceFact);
      facts.SourceLivenessComplete =
          facts.SourceLiveness != TransferSourceLiveness::Indeterminate;
    } else if (facts.InitMaskComplete) {
      facts.SourceLiveness = facts.InitMask == 0
                                 ? TransferSourceLiveness::Uninitialized
                                 : TransferSourceLiveness::Live;
      facts.SourceLivenessComplete = true;
    }
    facts.ObligationFactsComplete = facts.SourceLivenessComplete;
  }

  if (facts.SourceCategory == TransferSourceCategory::NoSourcePlace) {
    facts.Reachability = TransferReachability::None;
  } else if (facts.SourceView == TransferSourceView::UniqueHandle) {
    facts.Reachability = TransferReachability::RootAndDependentViews;
  } else if (facts.SourceView == TransferSourceView::SharedHandle ||
             facts.SourceView == TransferSourceView::RawHandle ||
             facts.SourceView == TransferSourceView::CallableIdentity) {
    facts.Reachability = TransferReachability::BindingAndDependentViews;
  } else {
    facts.Reachability = TransferReachability::ExactSubtree;
  }

  facts.BorrowStateComplete = true;
  auto palSnapshot = snapshotState ? snapshotState->PAL.snapshot()
                                   : PALCheckerState.snapshot();
  facts.ActiveDerivedBorrow =
      (identityPath && palSnapshot.verifyInvalidation(identityPath).has_value()) ||
      (legacyShadowPlan.ReferentPath &&
       palSnapshot.verifyInvalidation(legacyShadowPlan.ReferentPath).has_value());
  facts.SourceTransferAuthorityComplete = sourceInfo != nullptr;
  facts.SourceTransferAuthorized =
      sourceHasTransferBinding && sourceInfo && !sourceInfo->IsPlaceAlias &&
      (!sourceInfo->IsFunctionParameter || sourceCarriesCedeContract);
  if (sourceInfo && sourceCarriesCedeContract && facts.SourcePlace &&
      facts.ObligationFactsComplete) {
    facts.ObligationBefore =
        facts.SourceLiveness == TransferSourceLiveness::Live
            ? TransferObligationState::Outstanding
            : TransferObligationState::Discharged;
    if (facts.ObligationBefore == TransferObligationState::Outstanding)
      facts.ObligationRoot = facts.SourcePlace->root();
  } else if (sourceInfo && !sourceInfo->IsCeded) {
    facts.ObligationFactsComplete = true;
  }

  facts.DropLiabilityComplete = actualOwnership.has_value();
  if (facts.DropLiabilityComplete) {
    facts.CarriesDropLiability =
        *actualOwnership == ValueOwnership::Owned ||
        *actualOwnership == ValueOwnership::SharedHandle;
  }
  if (!facts.CarriesDropLiability) {
    facts.LiabilityIdentityComplete = facts.DropLiabilityComplete;
  } else if (facts.SourcePlace) {
    facts.LiabilityIdentity = facts.SourcePlace->root().canonicalKey();
    facts.LiabilityIdentityComplete = true;
  }
  return facts;
}

TransferCopyProof Sema::queryExplicitCedeStage0CopyProof(
    const std::shared_ptr<Type> &type) {
  if (!type || type->isUnknown())
    return TransferCopyProof::Indeterminate;
  if (isNominalScalarReadOnly(type))
    return TransferCopyProof::ProvenCopy;
  if (type->isUniquePtr() || type->isSharedPtr())
    return TransferCopyProof::ProvenNonCopy;
  if (type->isFunction() || type->isDynFn())
    return getCallableReceiverMode(*type) == CallableReceiverMode::Consuming
        ? TransferCopyProof::ProvenNonCopy : TransferCopyProof::ProvenCopy;
  if (type->isRawPointer() || type->isReference() || type->isVoid() || type->isBoolean() ||
      type->isInteger() || type->isFloatingPoint() || type->isAddrType() ||
      type->isOAddrType())
    return TransferCopyProof::ProvenCopy;
  if (type->isArray())
    return queryExplicitCedeStage0CopyProof(type->getArrayElementType());
  if (!type->isShape())
    return TransferCopyProof::ProvenNonCopy;
  auto shapeType = std::dynamic_pointer_cast<ShapeType>(type);
  const ShapeDecl *shape = shapeType ? shapeType->Decl : nullptr;
  if (!shape) {
    auto found = ShapeMap.find(type->getSoulName());
    if (found != ShapeMap.end())
      shape = found->second;
  }
  if (!shape)
    return TransferCopyProof::Indeterminate;
  if (!shape->HasExplicitDrop && !shape->Members.empty() &&
      std::all_of(shape->Members.begin(), shape->Members.end(),
                  [](const ShapeMember &member) {
                    return member.IsUnitVariant;
                  }))
    return TransferCopyProof::ProvenCopy;
  const bool isSyntheticAnonRec = shape && shape->IsCompilerSynthesized &&
                                  shape->Name.rfind("__Toka_Anon_Rec_", 0) == 0;
  const bool isSyntheticClosure = shape && shape->IsCompilerSynthesized &&
                                  shape->Name.rfind("__Closure_", 0) == 0;
  if (shape && (isSyntheticAnonRec || isSyntheticClosure)) {
    if (isSyntheticClosure) {
      auto foundMethods = MethodDecls.find(shape->Name);
      if (foundMethods != MethodDecls.end()) {
        auto callIt = foundMethods->second.find("call");
        if (callIt != foundMethods->second.end() && callIt->second &&
            callIt->second->IsClosureInvoke &&
            callIt->second->ClosureReceiver == CallableReceiverMode::Consuming)
          return TransferCopyProof::ProvenNonCopy;
        auto invIt = foundMethods->second.find("__invoke");
        if (invIt != foundMethods->second.end() && invIt->second &&
            invIt->second->IsClosureInvoke &&
            invIt->second->ClosureReceiver == CallableReceiverMode::Consuming)
          return TransferCopyProof::ProvenNonCopy;
      }
    }
    bool sawIndeterminate = false;
    for (const auto &member : shape->Members) {
      const auto memberProof = queryExplicitCedeStage0CopyProof(
          resolveExplicitCedeStage0TypeReadOnly(getPhysicalType(member)));
      if (memberProof == TransferCopyProof::ProvenNonCopy)
        return TransferCopyProof::ProvenNonCopy;
      sawIndeterminate |=
          memberProof == TransferCopyProof::Indeterminate;
    }
    return sawIndeterminate ? TransferCopyProof::Indeterminate
                            : TransferCopyProof::ProvenCopy;
  }
  auto proof = Slice4CopyProofs.find(shape);
  if (proof != Slice4CopyProofs.end() &&
      proof->second != Slice1CopyProof::Unknown)
    return proof->second == Slice1CopyProof::ProvenCopy
               ? TransferCopyProof::ProvenCopy
               : TransferCopyProof::ProvenNonCopy;

  const ShapeDecl *recipeShape =
      shape->InstantiationTemplate ? shape->InstantiationTemplate : shape;
  auto recipe = Slice4CopyRecipes.find(recipeShape);
  if (recipe == Slice4CopyRecipes.end())
    return TransferCopyProof::Indeterminate;
  if (recipe->second.Kind == Slice4CopyRecipeKind::Never)
    return TransferCopyProof::ProvenNonCopy;
  if (recipe->second.Kind == Slice4CopyRecipeKind::Always)
    return TransferCopyProof::ProvenCopy;
  if (recipe->second.Kind != Slice4CopyRecipeKind::All)
    return TransferCopyProof::Indeterminate;

  const auto &arguments =
      shapeType && !shapeType->GenericArgs.empty()
          ? shapeType->GenericArgs
          : shape->InstantiationArgs;
  if (arguments.size() != recipeShape->GenericParams.size())
    return TransferCopyProof::Indeterminate;
  auto normalized = [](std::string name) {
    if (!name.empty() && name.front() == '\'')
      name.erase(name.begin());
    return name;
  };
  bool sawIndeterminate = false;
  for (const auto &requirement : recipe->second.Requirements) {
    size_t index = 0;
    while (index < recipeShape->GenericParams.size() &&
           normalized(recipeShape->GenericParams[index].Name) !=
               normalized(requirement))
      ++index;
    if (index == recipeShape->GenericParams.size())
      return TransferCopyProof::Indeterminate;
    const auto argumentProof =
        queryExplicitCedeStage0CopyProof(arguments[index]);
    if (argumentProof == TransferCopyProof::ProvenNonCopy)
      return TransferCopyProof::ProvenNonCopy;
    sawIndeterminate |= argumentProof == TransferCopyProof::Indeterminate;
  }
  return sawIndeterminate ? TransferCopyProof::Indeterminate
                          : TransferCopyProof::ProvenCopy;
}

ExplicitCedePlan Sema::completeExplicitCedeStage0CallPlan(
    ExplicitCedePreparedFacts facts, const std::shared_ptr<Type> &argumentType,
    const std::shared_ptr<Type> &destinationType, bool formalIsCeded,
    bool formalIsInit, TransferFormalDeclarationFacts formalDeclaration,
    TransferDestination destination, TransferEligibilityContext context,
    bool readOnlyTypes) {
  auto actual =
      argumentType
          ? (readOnlyTypes ? resolveExplicitCedeStage0TypeReadOnly(argumentType)
                           : resolveType(argumentType, false))
          : nullptr;
  auto formal =
      destinationType
          ? (readOnlyTypes
                 ? resolveExplicitCedeStage0TypeReadOnly(destinationType)
                 : resolveType(destinationType, false))
          : nullptr;
  const bool callBoundary =
      destination == TransferDestination::CalleeParameter ||
      destination == TransferDestination::Receiver;
  auto canonicalReadOnlyScalar = [](const std::shared_ptr<Type> &candidate) {
    auto primitive = std::dynamic_pointer_cast<PrimitiveType>(candidate);
    if (!primitive)
      return candidate ? candidate->toString() : std::string{};
    bool target32 = false;
    if (!Parser::TargetTriple.empty()) {
      const std::string &triple = Parser::TargetTriple;
      target32 = triple.find("wasm32") != std::string::npos ||
                 triple.find("i386") != std::string::npos ||
                 triple.find("i686") != std::string::npos ||
                 (triple.find("arm") != std::string::npos &&
                  triple.find("64") == std::string::npos &&
                  triple.find("armv8") == std::string::npos);
    }
    if (primitive->Name == "usize" || primitive->Name == "Addr" ||
        primitive->Name == "OAddr")
      return target32 ? std::string("u32") : std::string("u64");
    if (primitive->Name == "isize")
      return target32 ? std::string("i32") : std::string("i64");
    if (primitive->Name == "byte")
      return std::string("u8");
    return primitive->Name;
  };
  auto readOnlyAnonymousRecordCompatible = [&](const std::shared_ptr<Type> &target,
                                                const std::shared_ptr<Type> &source) {
    auto targetShape = std::dynamic_pointer_cast<ShapeType>(target);
    auto sourceShape = std::dynamic_pointer_cast<ShapeType>(source);
    if (!targetShape || !sourceShape || !targetShape->Decl ||
        !sourceShape->Decl ||
        targetShape->Name.rfind("__Toka_Anon_Rec_", 0) != 0 ||
        sourceShape->Name.rfind("__Toka_Anon_Rec_", 0) != 0 ||
        targetShape->Decl->Members.size() !=
            sourceShape->Decl->Members.size())
      return false;
    for (size_t index = 0; index < targetShape->Decl->Members.size(); ++index) {
      const auto &targetMember = targetShape->Decl->Members[index];
      const auto &sourceMember = sourceShape->Decl->Members[index];
      if (Type::stripMorphology(targetMember.Name) !=
          Type::stripMorphology(sourceMember.Name))
        return false;
      auto targetType = resolveExplicitCedeStage0TypeReadOnly(
          Sema::getPhysicalType(targetMember));
      auto sourceType = resolveExplicitCedeStage0TypeReadOnly(
          Sema::getPhysicalType(sourceMember));
      if (!targetType || !sourceType || targetType->isUnknown() ||
          sourceType->isUnknown() ||
          (!targetType->equals(*sourceType) &&
           (stage0Morphology(targetType) != stage0Morphology(sourceType) ||
            Type::stripMorphology(targetType->toString()) !=
                Type::stripMorphology(sourceType->toString()))))
        return false;
    }
    return true;
  };
  facts.FormalTypeKey =
      formal && !formal->isUnknown() ? formal->toString() : std::string{};
  facts.Destination = destination;
  facts.EligibilityContext = context;
  const auto *dynReturn = destination == TransferDestination::Return
                              ? dynamic_cast<const DynTraitType *>(formal.get())
                              : nullptr;
  const bool exactReadOnlyCompatibility =
      readOnlyTypes && actual && formal && !actual->isUnknown() &&
      !formal->isUnknown() &&
      (formal->equals(*actual) ||
       (dynReturn && hasOrdinaryDynImpl(*dynReturn, actual)) ||
       canonicalReadOnlyScalar(formal) == canonicalReadOnlyScalar(actual) ||
       readOnlyAnonymousRecordCompatible(formal, actual) ||
       (stage0Morphology(formal) == stage0Morphology(actual) &&
        Type::stripMorphology(formal->toString()) ==
            Type::stripMorphology(actual->toString())));
  facts.TypeCompatibility =
      actual && formal && !actual->isUnknown() && !formal->isUnknown()
          ? ((readOnlyTypes ? exactReadOnlyCompatibility
                            : isTypeCompatible(formal, actual)) ||
                     (!callBoundary && formal->typeKind == actual->typeKind &&
                      formal->getSoulName() == actual->getSoulName())
                 ? TransferTypeCompatibility::Compatible
                 : TransferTypeCompatibility::Incompatible)
          : (!callBoundary && actual && !actual->isUnknown()
                 ? TransferTypeCompatibility::Compatible
                 : TransferTypeCompatibility::Indeterminate);

  if (!callBoundary || formalIsInit) {
    facts.FormalContract = TransferFormalContract::None;
    facts.DeclaredFormalMorphology = TransferFormalMorphology::None;
    facts.FormalMorphology = TransferFormalMorphology::None;
    facts.FormalOwnership = TransferFormalOwnershipKind::None;
    facts.FormalTransferClass = TransferFormalTransferClass::None;
    facts.FormalContractOrigin = TransferFormalContractOrigin::None;
    facts.FormalDeclarationFactsComplete = true;
  } else {
    facts.FormalContract = formalIsCeded ? TransferFormalContract::Cede
                                         : TransferFormalContract::Ordinary;
    facts.DeclaredFormalMorphology = formalDeclaration.DeclaredMorphology;
    facts.FormalMorphology = stage0Morphology(formal);
    facts.FormalContractOrigin = formalDeclaration.ContractOrigin;
    facts.FormalDeclarationFactsComplete = formalDeclaration.Complete;
    if (formal && !formal->isUnknown()) {
      if (formal->isRawPointer())
        facts.FormalOwnership = TransferFormalOwnershipKind::RawIdentity;
      else if (formal->isReference())
        facts.FormalOwnership = TransferFormalOwnershipKind::Borrowed;
      else if (formal->isFunction() || formal->isDynFn())
        facts.FormalOwnership =
            TransferFormalOwnershipKind::CallableIdentity;
      else {
        switch (formal->valueOwnership(this)) {
        case ValueOwnership::Trivial:
          facts.FormalOwnership = TransferFormalOwnershipKind::PlainValue;
          break;
        case ValueOwnership::BorrowedView:
          facts.FormalOwnership = TransferFormalOwnershipKind::Borrowed;
          break;
        case ValueOwnership::SharedHandle:
        case ValueOwnership::Owned:
          facts.FormalOwnership = TransferFormalOwnershipKind::Owning;
          break;
        }
      }
      if (facts.FormalContractOrigin ==
          TransferFormalContractOrigin::GenericValueDeclaration)
        facts.FormalTransferClass =
            formalIsCeded ? TransferFormalTransferClass::ValueTransfer
                          : TransferFormalTransferClass::BorrowCapture;
      else if (facts.FormalMorphology ==
                   TransferFormalMorphology::RawHandle ||
               facts.FormalMorphology == TransferFormalMorphology::Reference)
        facts.FormalTransferClass =
            TransferFormalTransferClass::IdentityTransfer;
      else if (facts.FormalMorphology ==
               TransferFormalMorphology::Callable)
        facts.FormalTransferClass =
            TransferFormalTransferClass::CallableTransfer;
      else if (facts.FormalMorphology ==
                   TransferFormalMorphology::DirectValue &&
               facts.FormalOwnership ==
                   TransferFormalOwnershipKind::Borrowed)
        facts.FormalTransferClass =
            TransferFormalTransferClass::IdentityTransfer;
      else if (!formalIsCeded)
        facts.FormalTransferClass =
            TransferFormalTransferClass::BorrowCapture;
      else if (facts.FormalMorphology ==
                   TransferFormalMorphology::UniqueHandle ||
               facts.FormalMorphology ==
                   TransferFormalMorphology::SharedHandle)
        facts.FormalTransferClass =
            TransferFormalTransferClass::OwnershipTransfer;
      else
        facts.FormalTransferClass =
            TransferFormalTransferClass::ValueTransfer;
      facts.FormalCapabilities.Complete = true;
      const bool hatted = formal->isPointer() || formal->isSmartPointer() ||
                          formal->isReference();
      facts.FormalCapabilities.HandleRebindable = hatted && formal->IsWritable;
      auto formalPayload = hatted ? formal->getPointeeType() : formal;
      facts.FormalCapabilities.PayloadWritable =
          formalPayload && formalPayload->IsWritable;
    }
  }
  return prepareExplicitCedePlan(facts);
}

std::string
Sema::makeExplicitCedeStage0NonCallGroupIdentity(ASTNode *site,
                                                 const std::string &boundary) {
  if (!site)
    return {};
  const auto full = DiagnosticEngine::SrcMgr
                        ? DiagnosticEngine::SrcMgr->getFullSourceLoc(site->Loc)
                        : FullSourceLoc{};
  std::string moduleOrigin;
  if (ModuleScope *module = getLexicalModule(site->Loc);
      module && !module->ShadowCrateId.empty() &&
      !module->ShadowLogicalModulePath.empty())
    moduleOrigin = "crate:" + module->ShadowCrateId +
                   ";module:" + module->ShadowLogicalModulePath;
  if (moduleOrigin.empty())
    moduleOrigin = "crate:external;module:source";
  if (!full.isValid() || moduleOrigin.empty())
    return {};
  std::string lexicalOwner = moduleOrigin + ";owner:module";
  if (CurrentFunction) {
    if (auto instance = InstantiationSemanticKeys.find(CurrentFunction);
        instance != InstantiationSemanticKeys.end()) {
      lexicalOwner = instance->second;
    } else {
      FunctionDecl *sourceFunction = CurrentFunction->TemplateOrigin
                                         ? CurrentFunction->TemplateOrigin
                                         : CurrentFunction;
      auto ownerLocation =
          DiagnosticEngine::SrcMgr
              ? DiagnosticEngine::SrcMgr->getFullSourceLoc(sourceFunction->Loc)
              : FullSourceLoc{};
      lexicalOwner = moduleOrigin + ";function:" + sourceFunction->Name;
      if (ownerLocation.isValid())
        lexicalOwner += ";declaration:" + std::to_string(ownerLocation.Line) +
                        ":" + std::to_string(ownerLocation.Column);
    }
  }
  return "non-call-group:v2;" + lexicalOwner + ";boundary:" + boundary +
         ";site:" + std::to_string(full.Line) + ":" +
         std::to_string(full.Column);
}

void Sema::invalidateReturnSourceProof(Expr *expression, bool unknown) {
  invalidateByteBuffer(expression);
  auto proofPath = makeAccessPath(expression);
  if (!proofPath.RootID) m_TaskResults.clear();
  else {
    m_TaskResults.erase(proofPath.RootID);
    m_TaskResults.erase(canonicalizeAccessPath(proofPath).RootID);
    SymbolInfo *taskStorage = nullptr;
    if (CurrentScope->findSymbolByID(proofPath.RootID, taskStorage) && taskStorage &&
        taskStorage->TypeObj && (taskStorage->TypeObj->isRawPointer() || taskStorage->TypeObj->isReference()))
      m_TaskResults.clear();
  }
  SymbolInfo *proofBinding = nullptr;
  if (!proofPath.RootID) m_IndependentValues.clear();
  else {
    m_IndependentValues.erase(proofPath.RootID);
    m_IndependentValues.erase(canonicalizeAccessPath(proofPath).RootID);
    if (CurrentScope->findSymbolByID(proofPath.RootID, proofBinding) && proofBinding) {
      if (proofBinding->TypeObj && proofBinding->TypeObj->isRawPointer())
        m_IndependentValues.clear();
      if (proofBinding->CurrentReferenceTargets) {
        if (proofBinding->CurrentReferenceTargets->empty()) m_IndependentValues.clear();
        for (const auto &target : *proofBinding->CurrentReferenceTargets)
          m_IndependentValues.erase(canonicalizeAccessPath(target).RootID);
      }
      m_IndependentValues.erase(proofBinding->BorrowedPath.RootID);
    }
  }
  while (expression) {
    if (auto *cast = dynamic_cast<CastExpr *>(expression))
      expression = cast->Expression.get();
    else if (auto *address = dynamic_cast<AddressOfExpr *>(expression))
      expression = address->Expression.get();
    else if (auto *unary = dynamic_cast<UnaryExpr *>(expression))
      expression = unary->RHS.get();
    else
      break;
  }
  const auto directPath = makeAccessPath(expression);
  SymbolInfo *directBinding = nullptr;
  if (unknown && directPath.RootID &&
      CurrentScope->findSymbolByID(directPath.RootID, directBinding) &&
      directBinding && directBinding->TypeObj && directBinding->TypeObj->isReference())
    directBinding->CurrentReferenceTargets = std::vector<AccessPath>{};
  auto path = canonicalizeAccessPath(makeAccessPath(expression));
  if (path.RootID) m_ReturnSourceInvalidatedRoots.insert(path.RootID);
  if (path.RootID && unknown) m_ReturnSourceUnknownRoots.insert(path.RootID);
  SymbolInfo *binding = nullptr;
  std::string name;
  if (path && CurrentScope->findVariableWithDeref(path.RootName, binding, name) &&
      binding) {
    m_ReturnSourceInvalidatedRoots.insert(binding->SymbolID);
    if (unknown) m_ReturnSourceUnknownRoots.insert(binding->SymbolID);
    if (binding->BorrowedPath.RootID)
      m_ReturnSourceInvalidatedRoots.insert(binding->BorrowedPath.RootID);
    if (binding->BorrowedPath.RootID && unknown)
      m_ReturnSourceUnknownRoots.insert(binding->BorrowedPath.RootID);
  }
}

bool Sema::hasBorrowedValueFields(std::shared_ptr<toka::Type> type) {
  // Presence only, never a proof of independence. Follow exact resolved
  // declarations, including enum payloads; no short-name special cases.
  std::set<const ShapeDecl *> active;
  std::function<bool(std::shared_ptr<Type>)> visit = [&](std::shared_ptr<Type> current) {
    current = resolveExplicitCedeStage0TypeReadOnly(current);
    if (!current || current->isUnknown()) return false;
    if (current->isReference()) return true;
    if (current->isRawPointer()) return false;
    auto ownership = queryExplicitCedeStage0OwnershipReadOnly(current);
    if (ownership && *ownership == ValueOwnership::BorrowedView) return true;
    if (current->isUniquePtr() || current->isSharedPtr()) return visit(current->getPointeeType());
    if (current->isArray()) return visit(current->getArrayElementType());
    auto shape = std::dynamic_pointer_cast<ShapeType>(current);
    if (!shape || !shape->Decl || !active.insert(shape->Decl).second) return false;
    std::map<std::string, std::shared_ptr<Type>> substitutions;
    if (shape->GenericArgs.size() == shape->Decl->GenericParams.size()) {
      for (size_t i = 0; i < shape->GenericArgs.size(); ++i)
        substitutions[shape->Decl->GenericParams[i].Name] = shape->GenericArgs[i];
    }
    bool borrowed = false;
    for (const auto &member : shape->Decl->Members) {
      if (shape->Decl->Kind == ShapeKind::Enum) {
        for (const auto &payload : member.SubMembers) {
          auto pType = getPhysicalType(payload);
          if (pType && !substitutions.empty()) pType = pType->substitute(substitutions);
          borrowed |= visit(pType);
        }
        if (member.SubMembers.empty() && !member.IsUnitVariant) {
          auto mType = getPhysicalType(member);
          if (mType && !substitutions.empty()) mType = mType->substitute(substitutions);
          borrowed |= visit(mType);
        }
      } else {
        auto mType = getPhysicalType(member);
        if (mType && !substitutions.empty()) mType = mType->substitute(substitutions);
        borrowed |= visit(mType);
      }
    }
    active.erase(shape->Decl);
    return borrowed;
  };
  return visit(type);
}

bool Sema::hasCompleteValueStorage(Expr *expression, bool *sawNull) {
  if (sawNull) *sawNull = false;
  if (!expression || !expression->ResolvedType) return false;
  std::set<const ShapeDecl *> activeTypes;
  std::set<const FunctionDecl *> activeFactories;
  // A null raw field has no referent. Recover that fact only from the
  // current checked construction, never from a type name, a stale binding
  // initializer, or absence of dependency roots. This is the empty-storage
  // base case, not permission to take an element or assume a live extent.
  auto transparentStorageSource = [](Expr *source) {
    while (source) {
      if (auto *cast = dynamic_cast<CastExpr *>(source);
          cast && (cast->Kind == CastKind::Ascription || cast->Kind == CastKind::Implicit ||
                   dynamic_cast<NullExpr *>(cast->Expression.get()))) source = cast->Expression.get();
      else if (auto *unsafe = dynamic_cast<UnsafeExpr *>(source)) source = unsafe->Expression.get();
      else if (auto *cede = dynamic_cast<CedeExpr *>(source)) source = cede->Value.get();
      else break;
    }
    return source;
  };
  std::function<bool(std::shared_ptr<Type>, Expr *)> storageComplete =
      [&](std::shared_ptr<Type> type, Expr *source) -> bool {
    type = resolveExplicitCedeStage0TypeReadOnly(type);
    source = transparentStorageSource(source);
    if (!type || type->isUnknown() || type->isUninit() ||
        type->isFunction() || type->isDynFn() || type->isAddrType() || type->isOAddrType())
      return false;
    if (type->isRawPointer()) {
      const bool null = type->IsNullable && source && dynamic_cast<NullExpr *>(source);
      if (null && sawNull) *sawNull = true;
      return null;
    }
    if (hasCanonicalOwningStringStorage(type)) return true;
    if (type->isUniquePtr() || type->isSharedPtr())
      return storageComplete(type->getPointeeType(), nullptr);
    if (type->isArray()) return storageComplete(type->getArrayElementType(), nullptr);
    // These identities still require the actual-source collector below;
    // their carrier representation is not an independent raw field.
    if (queryExplicitCedeStage0OwnershipReadOnly(type) == ValueOwnership::BorrowedView)
      return true;
    if (!type->isShape()) return type->typeKind == Type::Primitive;
    auto shape = std::dynamic_pointer_cast<ShapeType>(type);
    if (!shape || !shape->Decl) return false;
    if (shape->Decl->Kind == ShapeKind::Enum) {
      auto *constructor = dynamic_cast<CallExpr *>(source);
      const bool directConstructor = constructor && constructor->ResolvedShape == shape->Decl &&
          constructor->MatchedMemberIdx >= 0;
      std::set<size_t> variants;
      if (directConstructor) variants.insert(constructor->MatchedMemberIdx);
      else if (auto known = m_EnumExpressionResults.find(source);
               known != m_EnumExpressionResults.end() && known->second &&
               known->second->Declaration == shape->Decl &&
               known->second->Producer && known->second->Producer == CurrentFunction)
        variants = known->second->Variants;
      if (!variants.empty()) {
        if (!activeTypes.insert(shape->Decl).second) return false;
        bool complete = true;
        for (auto variant : variants) {
          if (variant >= shape->Decl->Members.size()) { complete = false; break; }
          const auto &member = shape->Decl->Members[variant];
          const size_t count = member.IsUnitVariant ? 0 : member.SubMembers.empty() ? 1 : member.SubMembers.size();
          if (directConstructor && constructor->Args.size() != count) { complete = false; break; }
          for (size_t slot = 0; slot < count; ++slot) {
            auto payload = getPhysicalType(member.SubMembers.empty() ? member : member.SubMembers[slot]);
            // Current construction may supply actual slot facts. A named
            // value only supplies its live variant: never replay old payload
            // initializers after mutation, or inspect inactive variants.
            complete &= storageComplete(payload,
                directConstructor ? constructor->Args[slot].get() : nullptr);
          }
        }
        activeTypes.erase(shape->Decl);
        return complete;
      }
    }
    std::shared_ptr<Type> remembered = source ? source->KnownNullRawStorageType : nullptr;
    if (!remembered) {
      if (auto *variable = dynamic_cast<VariableExpr *>(source);
          variable && variable->ResolvedBindingID) {
        auto found = m_NullStorageBindings.find(variable->ResolvedBindingID);
        if (found != m_NullStorageBindings.end()) remembered = found->second;
      }
    }
    // Only the outer value permission is irrelevant to a storage-source fact;
    // element morphology, nullable and blocked attributes remain exact.
    if (remembered && remembered->isShape() &&
        remembered->withAttributes(false, remembered->IsNullable, remembered->IsBlocked)->equals(
            *type->withAttributes(false, type->IsNullable, type->IsBlocked))) {
      if (sawNull) *sawNull = true;
      return true;
    }
    // A zero-argument, single-return producer may forward its checked
    // construction. No body execution or name-based parameter substitution
    // is performed here; cold, invalid and recursive producers stay unknown.
    if (auto *call = dynamic_cast<CallExpr *>(source); call && call->Args.empty()) {
      auto *function = call->ResolvedFn;
      auto checked = m_RawAddressReturns.find(function);
      if (function && function->Args.empty() && function->Body &&
          function->Body->Statements.size() == 1 &&
          function->ResolvedReturnType && source->ResolvedType &&
          function->ResolvedReturnType->equals(*source->ResolvedType) &&
          checked != m_RawAddressReturns.end() && checked->second.Checked &&
          checked->second.Valid && activeFactories.insert(function).second) {
        auto *returned = dynamic_cast<ReturnStmt *>(function->Body->Statements.front().get());
        const bool complete = returned && returned->ReturnValue &&
            returned->ReturnValue->ResolvedType &&
            returned->ReturnValue->ResolvedType->equals(*source->ResolvedType) &&
            storageComplete(type, returned->ReturnValue.get());
        activeFactories.erase(function);
        return complete;
      }
    }
    if (!activeTypes.insert(shape->Decl).second) return false;
    auto *construction = dynamic_cast<InitStructExpr *>(source);
    auto constructedType = construction
        ? std::dynamic_pointer_cast<ShapeType>(construction->ResolvedType) : nullptr;
    if (!constructedType || constructedType->Decl != shape->Decl ||
        !constructedType->equals(*type)) construction = nullptr;
    std::map<std::string, std::shared_ptr<Type>> substitutions;
    if (!shape->Decl->GenericParams.empty()) {
      if (shape->GenericArgs.size() != shape->Decl->GenericParams.size()) return false;
      for (size_t index = 0; index < shape->GenericArgs.size(); ++index)
        substitutions[shape->Decl->GenericParams[index].Name] = shape->GenericArgs[index];
    }
    auto fieldComplete = [&](const ShapeMember &field) {
      auto fieldType = getPhysicalType(field);
      if (fieldType && !substitutions.empty()) fieldType = fieldType->substitute(substitutions);
      Expr *fieldSource = nullptr;
      if (construction) {
        auto found = std::find_if(construction->Members.begin(), construction->Members.end(),
            [&](const auto &member) {
              return Type::stripMorphology(member.first) == Type::stripMorphology(field.Name);
            });
        if (found != construction->Members.end()) fieldSource = found->second.get();
        else fieldSource = field.DefaultValue.get();
      }
      return storageComplete(fieldType, fieldSource);
    };
    bool complete = true;
    for (const auto &field : shape->Decl->Members) {
      if (shape->Decl->Kind == ShapeKind::Enum) {
        for (const auto &payload : field.SubMembers) complete &= fieldComplete(payload);
      } else complete &= fieldComplete(field);
    }
    activeTypes.erase(shape->Decl);
    return complete;
  };
  return storageComplete(expression->ResolvedType, expression);
}

void Sema::recordNullStorageExpression(Expr *expression, bool valid) {
  if (!valid || !expression || !expression->ResolvedType || !expression->ResolvedType->isShape()) return;
  // Only these expression forms can establish/forward the narrow fact. Do
  // not recursively inspect every shape-valued member access on the hot path.
  bool candidate = dynamic_cast<InitStructExpr *>(expression) != nullptr;
  if (auto *call = dynamic_cast<CallExpr *>(expression))
    candidate = call->Args.empty() || (call->ResolvedShape && call->ResolvedShape->Kind == ShapeKind::Enum);
  if (auto *variable = dynamic_cast<VariableExpr *>(expression))
    candidate = variable->ResolvedBindingID && m_NullStorageBindings.count(variable->ResolvedBindingID);
  if (auto *cede = dynamic_cast<CedeExpr *>(expression)) candidate = cede->Value->KnownNullRawStorageType != nullptr;
  if (auto *cast = dynamic_cast<CastExpr *>(expression)) candidate = cast->Expression->KnownNullRawStorageType != nullptr;
  if (auto *unsafe = dynamic_cast<UnsafeExpr *>(expression)) candidate = unsafe->Expression->KnownNullRawStorageType != nullptr;
  if (!candidate) return;
  bool sawNull = false;
  if (hasCompleteValueStorage(expression, &sawNull) && sawNull)
    expression->KnownNullRawStorageType = expression->ResolvedType->withAttributes(
        expression->ResolvedType->IsWritable, expression->ResolvedType->IsNullable,
        expression->ResolvedType->IsBlocked);
}

void Sema::recordNullStorageBinding(const AccessPath &place, Expr *source) {
  if (!place.RootID) return;
  m_NullStorageBindings.erase(place.RootID);
  if (!CurrentFunction || !place.Projections.empty()) return;
  if (source && source->KnownNullRawStorageType)
    m_NullStorageBindings[place.RootID] = source->KnownNullRawStorageType;
}

bool Sema::collectActualReturnReferents(
    Expr *expression, std::vector<AccessPath> &paths,
    std::vector<SourceLocation> *staticStorage,
    std::vector<AccessPath> *addressedStorage,
    bool *usedCurrentReference,
    std::map<std::string, ActualReturnFieldOrigins> *fields) {
  if (usedCurrentReference) *usedCurrentReference = false;
  std::set<uint64_t> visiting;
  std::vector<AccessPath> preparedPaths;
  std::vector<SourceLocation> preparedStatic;
  std::vector<AccessPath> preparedStorage;
  std::map<std::string, ActualReturnFieldOrigins> preparedFields;
  Expr *fieldOwner = expression;
  while (fieldOwner) {
    if (auto *cast = dynamic_cast<CastExpr *>(fieldOwner)) fieldOwner = cast->Expression.get();
    else if (auto *unsafe = dynamic_cast<UnsafeExpr *>(fieldOwner)) fieldOwner = unsafe->Expression.get();
    else if (auto *cede = dynamic_cast<CedeExpr *>(fieldOwner)) fieldOwner = cede->Value.get();
    else break;
  }
  if (fields && fieldOwner && fieldOwner->ResolvedType && fieldOwner->ResolvedType->isShape()) {
    // A mapped field does not prove unrelated storage at any nesting depth.
    // Inspect resolved instances (including array/variant payloads), without
    // instantiating types or mistaking a template's fields for an instance.
    if (!hasCompleteValueStorage(fieldOwner)) return false;
  }
  std::set<uint64_t> visitingStorage;
  std::function<bool(Expr *, std::vector<AccessPath> &)> visit;
  auto checkedSourcePath = [&](Expr *value) {
    auto path = makeAccessPath(value);
    Expr *root = value;
    while (auto *member = dynamic_cast<MemberExpr *>(root)) root = member->Object.get();
    if (auto *variable = dynamic_cast<VariableExpr *>(root);
        variable && variable->ResolvedBindingID) {
      SymbolInfo *resolved = nullptr;
      std::string name;
      if (!CurrentScope->findSymbolByID(variable->ResolvedBindingID, resolved, &name) ||
          !resolved) return AccessPath{};
      path.RootID = resolved->SymbolID;
      path.RootLoc = resolved->DeclLoc;
      path.RootName = Type::stripMorphology(name);
    }
    return path;
  };
  std::function<bool(Expr *, std::vector<AccessPath> &)> storageOrigin =
      [&](Expr *value, std::vector<AccessPath> &result) {
    while (value) {
      if (auto *cast = dynamic_cast<CastExpr *>(value))
        value = cast->Expression.get();
      else if (auto *unsafe = dynamic_cast<UnsafeExpr *>(value))
        value = unsafe->Expression.get();
      else
        break;
    }
    auto direct = checkedSourcePath(value);
    SymbolInfo *current = nullptr;
    if (direct.RootID) CurrentScope->findSymbolByID(direct.RootID, current);
    if (auto *selector = dynamic_cast<UnaryExpr *>(value);
        selector && selector->Op == TokenType::Ampersand &&
        selector->SelectsHandleIdentity) {
      // In &&r the inner & selects r's descriptor. Its current referent
      // targets describe the stored value, not the lifetime of this slot.
      if (!current || !current->TypeObj || !current->TypeObj->isReference() ||
          !selector->ResolvedType || !selector->ResolvedType->isReference() ||
          !direct.RootLoc.isValid()) return false;
      result.push_back(direct);
      preparedStorage.push_back(direct);
      return true;
    }
    if (current && current->CurrentReferenceTargets) {
      if (usedCurrentReference) *usedCurrentReference = true;
      if (current->CurrentReferenceTargets->empty()) return false;
      for (auto target : *current->CurrentReferenceTargets) {
        target.Projections.insert(target.Projections.end(), direct.Projections.begin(),
                                  direct.Projections.end());
        result.push_back(target);
        preparedStorage.push_back(target);
      }
      return true;
    }
    auto path = canonicalizeAccessPath(direct);
    if (!path || !path.RootID || !path.RootLoc.isValid()) return false;
    SymbolInfo *binding = nullptr;
    CurrentScope->findSymbolByID(path.RootID, binding);
    if (binding && binding->CurrentReferenceTargets) {
      if (usedCurrentReference) *usedCurrentReference = true;
      if (binding->CurrentReferenceTargets->empty()) return false;
      for (auto target : *binding->CurrentReferenceTargets) {
        target.Projections.insert(target.Projections.end(), path.Projections.begin(),
                                  path.Projections.end());
        result.push_back(target);
        preparedStorage.push_back(target);
      }
      return true;
    }
    auto *declaration = binding && binding->ASTPtr
        ? dynamic_cast<VariableDecl *>(static_cast<ASTNode *>(binding->ASTPtr))
        : nullptr;
    if (binding && binding->TypeObj && binding->TypeObj->isReference() &&
        !binding->IsFunctionParameter && declaration && declaration->Init &&
        declaration->Init->ResolvedType && declaration->Init->ResolvedType->isReference()) {
      // The soul of a reference binding denotes its already checked target,
      // not the local slot holding the reference. Follow only a reference
      // initializer here; an ordinary view initializer remains content, not
      // a proof of descriptor-storage lifetime.
      if (!visitingStorage.insert(binding->SymbolID).second) return false;
      const size_t storageStart = preparedStorage.size();
      std::vector<AccessPath> targets;
      const bool complete = visit(declaration->Init.get(), targets);
      visitingStorage.erase(binding->SymbolID);
      if (!complete || targets.empty()) return false;
      for (size_t index = storageStart; index < preparedStorage.size(); ++index)
        preparedStorage[index].Projections.insert(
            preparedStorage[index].Projections.end(),
            path.Projections.begin(), path.Projections.end());
      for (auto &target : targets) {
        target.Projections.insert(target.Projections.end(),
                                  path.Projections.begin(), path.Projections.end());
        result.push_back(canonicalizeAccessPath(target));
      }
      return true;
    }
    // An address denotes this place's storage, not the storage referenced by
    // its value. In particular, &view cannot inherit its literal's lifetime.
    result.push_back(path);
    preparedStorage.push_back(path);
    return true;
  };
  visit = [&](Expr *value, std::vector<AccessPath> &result) -> bool {
    if (!value) return false;
    if (isMemberReferenceConstruction(value))
      return storageOrigin(value, result);
    std::vector<SourceLocation> enumStatic;
    if (collectStaticEnumPayload(value, enumStatic)) {
      preparedStatic.insert(preparedStatic.end(), enumStatic.begin(), enumStatic.end());
      return true;
    }
    if (dynamic_cast<ViewStringExpr *>(value) || dynamic_cast<StringExpr *>(value)) {
      if (!value->Loc.isValid()) return false;
      preparedStatic.push_back(value->Loc);
      return true;
    }
    if (auto proof = taskResultFact(value); proof && !proof->TaskCarrier) {
      if (proof->Origin == TaskResultFact::Kind::Independent) return false;
      for (const auto &root : proof->Referents) {
        SymbolInfo *visible = nullptr;
        std::string name;
        if (!root.RootID || !CurrentScope->findVariableWithDeref(root.RootName, visible, name) ||
            !visible || visible->SymbolID != root.RootID) return false;
      }
      result.insert(result.end(), proof->Referents.begin(), proof->Referents.end());
      preparedStorage.insert(preparedStorage.end(), proof->AddressedStorage.begin(), proof->AddressedStorage.end());
      preparedStatic.insert(preparedStatic.end(), proof->StaticStorage.begin(), proof->StaticStorage.end());
      if (fields && value == fieldOwner) {
        for (const auto &[field, roots] : proof->FieldReferents) preparedFields[field].Referents = roots;
        for (const auto &[field, origins] : proof->FieldStaticStorage) preparedFields[field].StaticStorage = origins;
      }
      return !proof->Referents.empty() || !proof->StaticStorage.empty();
    }
    if (dynamic_cast<WaitExpr *>(value)) return false;
    if (auto *cast = dynamic_cast<CastExpr *>(value))
      return visit(cast->Expression.get(), result);
    if (auto *unsafe = dynamic_cast<UnsafeExpr *>(value))
      return visit(unsafe->Expression.get(), result);
    if (auto *cede = dynamic_cast<CedeExpr *>(value))
      return visit(cede->Value.get(), result);
    if (auto *pass = dynamic_cast<PassExpr *>(value))
      return visit(pass->Value.get(), result);
    if (auto *match = dynamic_cast<MatchExpr *>(value)) {
      auto it = m_ResolvedExpressionOrigins.find(match);
      if (it == m_ResolvedExpressionOrigins.end() || !it->second.Complete)
        return false;
      for (const auto &origin : it->second.Referents) {
        SymbolInfo *info = nullptr;
        std::string actualName;
        if (!CurrentScope ||
            !CurrentScope->findVariableWithDeref(origin.RootName, info, actualName) ||
            !info ||
            (origin.RootLoc.isValid() && info->DeclLoc.isValid() &&
             origin.RootLoc != info->DeclLoc))
          return false;
      }
      result.insert(result.end(), it->second.Referents.begin(),
                    it->second.Referents.end());
      preparedStorage.insert(preparedStorage.end(),
                             it->second.AddressedStorage.begin(),
                             it->second.AddressedStorage.end());
      preparedStatic.insert(preparedStatic.end(),
                            it->second.StaticStorage.begin(),
                            it->second.StaticStorage.end());
      if (it->second.UsedCurrentReference && usedCurrentReference)
        *usedCurrentReference = true;
      if (fields && value == fieldOwner) {
        for (const auto &[field, fieldOrigins] : it->second.Fields) {
          preparedFields[field].Referents.insert(
              preparedFields[field].Referents.end(),
              fieldOrigins.Referents.begin(), fieldOrigins.Referents.end());
          preparedFields[field].StaticStorage.insert(
              preparedFields[field].StaticStorage.end(),
              fieldOrigins.StaticStorage.begin(),
              fieldOrigins.StaticStorage.end());
        }
      }
      return !it->second.Referents.empty() || !it->second.StaticStorage.empty();
    }
    if (auto *address = dynamic_cast<AddressOfExpr *>(value))
      return storageOrigin(address->Expression.get(), result);
    if (auto *unary = dynamic_cast<UnaryExpr *>(value);
        unary && unary->Op == TokenType::Ampersand)
      return storageOrigin(unary->RHS.get(), result);
    if (auto *unary = dynamic_cast<UnaryExpr *>(value);
        unary && unary->Op == TokenType::Star)
      return visit(unary->RHS.get(), result);
    if (auto *member = dynamic_cast<MemberExpr *>(value)) {
      // A reference-valued field of a checked call result forwards that
      // field's mapped referents, not the temporary record's descriptor or
      // all sibling dependencies. Reuse the complete existing field mapper.
      if ((dynamic_cast<CallExpr *>(member->Object.get()) ||
           dynamic_cast<MethodCallExpr *>(member->Object.get())) &&
          member->ResolvedType && member->ResolvedType->isReference()) {
        auto ownerType = std::dynamic_pointer_cast<ShapeType>(
            resolveExplicitCedeStage0TypeReadOnly(member->Object->ResolvedType));
        if (!ownerType || !ownerType->Decl) return false;
        const ShapeMember *selected = nullptr;
        for (const auto &field : ownerType->Decl->Members)
          if (stripMemberAccessMarkers(field.Name) == stripMemberAccessMarkers(member->Member))
            selected = &field;
        auto fieldType = selected ? resolveExplicitCedeStage0TypeReadOnly(getPhysicalType(*selected)) : nullptr;
        if (!fieldType || !fieldType->equals(*member->ResolvedType)) return false;
        std::vector<AccessPath> allRoots;
        std::map<std::string, ActualReturnFieldOrigins> mapped;
        if (!collectActualReturnReferents(member->Object.get(), allRoots,
                                         nullptr, nullptr, nullptr, &mapped)) return false;
        const auto found = mapped.find(stripMemberAccessMarkers(member->Member));
        if (found == mapped.end() || (found->second.Referents.empty() &&
                                      found->second.StaticStorage.empty())) return false;
        result.insert(result.end(), found->second.Referents.begin(), found->second.Referents.end());
        // The selected &T refers to T storage, not any borrowed contents of
        // T (notably a local str descriptor backed by static characters).
        preparedStorage.insert(preparedStorage.end(), found->second.Referents.begin(),
                               found->second.Referents.end());
        preparedStatic.insert(preparedStatic.end(), found->second.StaticStorage.begin(),
                              found->second.StaticStorage.end());
        return true;
      }
      const auto path = checkedSourcePath(member);
      SymbolInfo *binding = nullptr;
      if (path.RootID && path.Projections.size() == 1 &&
          path.Projections.front().Kind == AccessProjectionKind::Field &&
          CurrentScope->findSymbolByID(path.RootID, binding) && binding &&
          !binding->IsFunctionParameter && !binding->HasBeenMutated &&
          !m_ReturnSourceInvalidatedRoots.count(path.RootID) &&
          !m_ReturnSourceUnknownRoots.count(path.RootID)) {
        auto *declaration = binding->ASTPtr
            ? dynamic_cast<VariableDecl *>(static_cast<ASTNode *>(binding->ASTPtr)) : nullptr;
        Expr *initializer = declaration ? declaration->Init.get() : nullptr;
        const std::vector<std::pair<std::string, std::unique_ptr<Expr>>> *members = nullptr;
        if (auto *record = dynamic_cast<AnonymousRecordExpr *>(initializer)) members = &record->Fields;
        if (auto *record = dynamic_cast<InitStructExpr *>(initializer)) members = &record->Members;
        if (members && initializer->ResolvedType && binding->TypeObj &&
            initializer->ResolvedType->equals(*binding->TypeObj)) {
          for (const auto &[name, source] : *members) {
            if (Type::stripMorphology(name) != path.Projections.front().Name) continue;
            const auto selectedType = member->ResolvedType ? member->ResolvedType
                : queryExplicitCedeStage0NonCallType(member, nullptr);
            if (!source->ResolvedType || !selectedType ||
                !source->ResolvedType->equals(*selectedType)) return false;
            // A checked field projection carries only that field's origins;
            // sibling dynamic dependencies cannot replace a static witness.
            return visit(source.get(), result);
          }
          return false;
        }
      }
    }
    if (auto *arr = dynamic_cast<ArrayExpr *>(value)) {
      for (const auto &elem : arr->Elements) {
        if (!visit(elem.get(), result)) return false;
      }
      return true;
    }
    if (auto *rep = dynamic_cast<RepeatedArrayExpr *>(value)) {
      return visit(rep->Value.get(), result);
    }
    if (auto *record = dynamic_cast<AnonymousRecordExpr *>(value)) {
      bool borrowed = false;
      for (const auto &[name, source] : record->Fields) {
        auto type = source->ResolvedType;
        auto ownership = queryExplicitCedeStage0OwnershipReadOnly(type);
        if (!type || !ownership) return false;
        if (!type->isReference() && *ownership != ValueOwnership::BorrowedView) {
          if (queryExplicitCedeStage0CopyProof(type) != TransferCopyProof::ProvenCopy)
            return false;
          continue;
        }
        borrowed = true;
        const size_t rootStart = result.size();
        const size_t staticStart = preparedStatic.size();
        if (!visit(source.get(), result)) return false;
        if (result.size() == rootStart && preparedStatic.size() == staticStart)
          return false;
        if (fields && value == fieldOwner) {
          auto &origins = preparedFields[Type::stripMorphology(name)];
          origins.Referents.insert(origins.Referents.end(), result.begin() + rootStart, result.end());
          origins.StaticStorage.insert(origins.StaticStorage.end(),
              preparedStatic.begin() + staticStart, preparedStatic.end());
        }
      }
      return borrowed;
    }
    auto *method = dynamic_cast<MethodCallExpr *>(value);
    auto *call = dynamic_cast<CallExpr *>(value);
    if ((method || call) && value->ExternalValueTracked) {
      if (!value->ExternalValueDependencies) return false;
      for (auto source : *value->ExternalValueDependencies) {
        if (!source.Projections.empty() &&
            source.Projections.back().Kind ==
                AccessProjectionKind::ExternalValue)
          source.Projections.pop_back();
        result.push_back(std::move(source));
      }
      return !value->ExternalValueDependencies->empty() ||
             safeBorrowFreeType(value->ResolvedType);
    }
    if (auto *init = dynamic_cast<InitStructExpr *>(value)) {
      auto shape = std::dynamic_pointer_cast<ShapeType>(init->ResolvedType);
      if (!shape || !shape->Decl) return false;
      std::map<std::string, std::shared_ptr<Type>> substitutions;
      if (shape->GenericArgs.size() == shape->Decl->GenericParams.size()) {
        for (size_t i = 0; i < shape->GenericArgs.size(); ++i)
          substitutions[shape->Decl->GenericParams[i].Name] = shape->GenericArgs[i];
      }
      bool borrowed = false;
      for (const auto &field : shape->Decl->Members) {
        auto fieldType = getPhysicalType(field);
        if (fieldType && !substitutions.empty())
          fieldType = fieldType->substitute(substitutions);
        auto type = resolveExplicitCedeStage0TypeReadOnly(fieldType);
        if (!type) return false;
        auto ownership = queryExplicitCedeStage0OwnershipReadOnly(type);
        if (!ownership) return false;
        if (type->isRawPointer() || *ownership != ValueOwnership::BorrowedView)
          continue;
        borrowed = true;
        auto fieldName = Type::stripMorphology(field.Name);
        auto initializer = std::find_if(init->Members.begin(), init->Members.end(),
            [&](const auto &entry) {
              return Type::stripMorphology(entry.first) == fieldName;
            });
        Expr *source = initializer == init->Members.end()
            ? field.DefaultValue.get() : initializer->second.get();
        const size_t rootStart = result.size();
        const size_t staticStart = preparedStatic.size();
        if (!visit(source, result)) return false;
        if (fields && value == fieldOwner) {
          auto &origins = preparedFields[fieldName];
          origins.Referents.insert(origins.Referents.end(), result.begin() + rootStart, result.end());
          origins.StaticStorage.insert(origins.StaticStorage.end(),
              preparedStatic.begin() + staticStart, preparedStatic.end());
        }
      }
      return borrowed;
    }
    if (method && !method->ResolvedFn && method->Method == "unwrap" &&
        method->Args.empty() && method->ResolvedType &&
        method->ResolvedType->isRawPointer() && !method->ResolvedType->IsNullable &&
        method->Object && method->Object->ResolvedType &&
        method->Object->ResolvedType->isRawPointer())
      return visit(method->Object.get(), result);
    if (method || call) {
      auto *formal = method ? method->ResolvedFn : call->ResolvedFn;
      if (!formal) return false;
      if (auto taskSummary = m_TaskResultSummaries.find(formal);
          taskSummary != m_TaskResultSummaries.end() && !taskSummary->second.TaskParameters.empty())
        return false; // A ceiling cannot replace an undischarged result projection.
      // Keep the selected contract's result-field association. An empty key
      // denotes a whole-result dependency, never an invented per-field fact.
      std::vector<std::pair<std::string, std::string>> dependencies;
      for (const auto &dependency : formal->LifeDependencies)
        dependencies.emplace_back("", dependency);
      for (const auto &field : formal->MemberDependencies)
        for (const auto &dependency : field.second)
          dependencies.emplace_back(field.first, dependency);
      if (dependencies.empty()) {
        // Only a completed, all-returns proof can replace the missing dynamic
        // mapping. Empty declarations and return types are not static evidence.
        auto found = m_ValidatedStaticReturnStorage.find(formal);
        auto actual = method ? method->ResolvedType : call->ResolvedType;
        if (found == m_ValidatedStaticReturnStorage.end() || found->second.empty() ||
            !actual || !formal->ResolvedReturnType ||
            !actual->equals(*formal->ResolvedReturnType) ||
            !isStaticReturnStorageCandidate(formal)) return false;
        if (formal->TemplateOrigin) {
          auto cached = InstantiationCache.find(formal->Name);
          if (cached == InstantiationCache.end() || !cached->second ||
              cached->second->Instance != formal ||
              cached->second->Validation != GenericSpecializationValidationState::Valid)
            return false;
        }
        preparedStatic.insert(preparedStatic.end(), found->second.begin(), found->second.end());
        return true;
      }
      for (const auto &[resultField, dependency] : dependencies) {
        auto formalPath = makeAccessPath(dependency);
        Expr *argument = nullptr;
        bool transfersValue = false;
        bool borrowsWholeStorage = false;
        for (size_t index = 0; index < formal->Args.size(); ++index) {
          if (Type::stripMorphology(formal->Args[index].Name) !=
              Type::stripMorphology(formalPath.RootName)) continue;
          transfersValue = formal->Args[index].IsCeded;
          auto storageReturn = m_WholeParameterStorageReturns.find(formal);
          borrowsWholeStorage = storageReturn != m_WholeParameterStorageReturns.end() &&
              storageReturn->second.count(index) != 0;
          if (method && index == 0) argument = method->Object.get();
          else if (method && index - 1 < method->Args.size())
            argument = method->Args[index - 1].get();
          else if (call && index < call->Args.size())
            argument = call->Args[index].get();
        }
        std::vector<AccessPath> roots;
        const size_t storageStart = preparedStorage.size();
        const size_t staticStart = preparedStatic.size();
        auto returnedType = method ? method->ResolvedType : call->ResolvedType;
        bool mappedProjection = false;
        bool addressesActualField = false;
        if (!transfersValue && fields && value == fieldOwner && formalPath.Projections.size() == 1 &&
            formalPath.Projections.front().Kind == AccessProjectionKind::Field && argument) {
          const auto actualPlace = makeAccessPath(argument);
          SymbolInfo *storage = nullptr;
          const bool checkedStorage = actualPlace.RootID && actualPlace.Projections.empty() &&
              CurrentScope->findSymbolByID(actualPlace.RootID, storage) && storage &&
              storage->ExactPlace.isDefinitelyLive() &&
              !m_ReturnSourceInvalidatedRoots.count(storage->SymbolID) &&
              !m_ReturnSourceUnknownRoots.count(storage->SymbolID);
          auto returnedShape = std::dynamic_pointer_cast<ShapeType>(
              resolveExplicitCedeStage0TypeReadOnly(returnedType));
          auto actualShape = std::dynamic_pointer_cast<ShapeType>(
              resolveExplicitCedeStage0TypeReadOnly(argument->ResolvedType));
          std::shared_ptr<Type> resultFieldType, actualFieldType;
          if (checkedStorage && returnedShape && returnedShape->Decl && actualShape && actualShape->Decl) {
            for (const auto &field : returnedShape->Decl->Members)
              if (stripMemberAccessMarkers(field.Name) == resultField)
                resultFieldType = resolveExplicitCedeStage0TypeReadOnly(getPhysicalType(field));
            for (const auto &field : actualShape->Decl->Members)
              if (stripMemberAccessMarkers(field.Name) == formalPath.Projections.front().Name)
                actualFieldType = resolveExplicitCedeStage0TypeReadOnly(getPhysicalType(field));
            addressesActualField = resultFieldType && resultFieldType->isReference() &&
                actualFieldType && resultFieldType->getPointeeType()->equals(*actualFieldType);
          }
        }
        if (addressesActualField) {
          // A returned &T may refer to the caller's actual T field storage.
          // That is not a borrowed value carried inside that field, and needs
          // no initializer-derived/static witness. Preserve its storage level.
          if (!storageOrigin(argument, roots)) return false;
        } else if (fields && value == fieldOwner && returnedType &&
            returnedType->isShape() &&
            queryExplicitCedeStage0OwnershipReadOnly(returnedType) != ValueOwnership::BorrowedView &&
            !formalPath.Projections.empty()) {
          auto actual = makeAccessPath(argument);
          SymbolInfo *binding = nullptr;
          if (!actual.RootID || !actual.Projections.empty() ||
              !CurrentScope->findSymbolByID(actual.RootID, binding) || !binding ||
              m_ReturnSourceInvalidatedRoots.count(binding->SymbolID) ||
              m_ReturnSourceUnknownRoots.count(binding->SymbolID))
            return false;
          const auto path = formalPath.toLegacyString();
          const auto dot = path.find('.');
          if (dot == std::string::npos) return false;
          auto found = binding->FieldDependencySet.find(path.substr(dot + 1));
          if (found != binding->FieldDependencySet.end() && !found->second.empty()) {
            for (const auto &dependency : found->second) {
              auto referent = canonicalizeAccessPath(makeAccessPath(dependency));
              if (!referent || !referent.RootID || !referent.RootLoc.isValid()) return false;
              roots.push_back(referent);
            }
          } else {
            // An empty dynamic field set may still have literal storage.
            // Replay only the checked, unmodified initializer's exact field;
            // a formal contract or absence of roots is not a static witness.
            auto *declaration = binding->ASTPtr && !binding->IsFunctionParameter
                ? dynamic_cast<VariableDecl *>(static_cast<ASTNode *>(binding->ASTPtr)) : nullptr;
            if (!declaration || !declaration->Init || !declaration->Init->ResolvedType)
              return false;
            std::vector<AccessPath> ignored;
            std::map<std::string, ActualReturnFieldOrigins> initializedFields;
            if (!collectActualReturnReferents(declaration->Init.get(), ignored,
                    nullptr, nullptr, nullptr, &initializedFields)) return false;
            auto exactField = initializedFields.find(path.substr(dot + 1));
            if (exactField == initializedFields.end() ||
                (exactField->second.Referents.empty() && exactField->second.StaticStorage.empty()))
              return false;
            roots = exactField->second.Referents;
            preparedStatic.insert(preparedStatic.end(), exactField->second.StaticStorage.begin(),
                                  exactField->second.StaticStorage.end());
          }
          mappedProjection = true;
        }
        // A consuming formal forwards dependencies carried by its value
        // (for example Option<&T>::unwrap), not the dying container slot.
        if (mappedProjection) {
          // FieldDependencySet already denotes the field's actual referent;
          // do not append the formal suffix to the underlying owner's bytes.
        } else if (borrowsWholeStorage) {
          // The checked callee borrowed this complete argument slot. A
          // reference identity argument denotes its descriptor here, not
          // that descriptor's current target (which storageOrigin follows).
          auto storage = makeAccessPath(argument);
          if (!storage || !storage.RootID || !storage.RootLoc.isValid()) return false;
          roots.push_back(storage);
          preparedStorage.push_back(storage);
        } else if (returnedType && !transfersValue &&
                   (returnedType->isReference() ||
                    (queryExplicitCedeStage0OwnershipReadOnly(returnedType) == ValueOwnership::BorrowedView &&
                     argument && argument->ResolvedType &&
                     queryExplicitCedeStage0OwnershipReadOnly(argument->ResolvedType) == ValueOwnership::Owned))) {
          // A non-consuming view of owning storage (e.g. string.as_str)
          // depends on that storage, not on borrowed siblings carried by an
          // enclosing Parsed/record. Do not turn decoded local bytes into the
          // input's lifetime merely because the record also contains rest.
          if (!storageOrigin(argument, roots)) return false;
        } else {
          bool carriedReference = false;
          if (returnedType && returnedType->isReference() && transfersValue) {
            const auto source = canonicalizeAccessPath(makeAccessPath(argument));
            SymbolInfo *binding = nullptr;
            if (source.RootID) CurrentScope->findSymbolByID(source.RootID, binding);
            if (binding && m_ReturnSourceUnknownRoots.count(binding->SymbolID))
              return false;
            if (binding && !binding->LifeDependencySet.empty()) {
              // These are the checked referents carried by the consumed
              // value. Their storage cannot be replaced by their contents
              // (Option<&str> must not turn &view into static characters).
              for (const auto &dependency : binding->LifeDependencySet) {
                auto target = canonicalizeAccessPath(makeAccessPath(dependency));
                if (!target || !target.RootID || !target.RootLoc.isValid() ||
                    target.RootID == source.RootID)
                  return false;
                roots.push_back(target);
                preparedStorage.push_back(target);
              }
              carriedReference = true;
            }
          }
          if (!carriedReference && !visit(argument, roots)) return false;
        }
        for (size_t index = storageStart; !mappedProjection && index < preparedStorage.size(); ++index)
          preparedStorage[index].Projections.insert(
              preparedStorage[index].Projections.end(),
              formalPath.Projections.begin(), formalPath.Projections.end());
        for (auto &path : roots) {
          if (!mappedProjection) path.Projections.insert(path.Projections.end(),
                                  formalPath.Projections.begin(), formalPath.Projections.end());
          result.push_back(canonicalizeAccessPath(path));
        }
        if (fields && value == fieldOwner) {
          auto &origins = preparedFields[resultField];
          for (const auto &path : roots)
            origins.Referents.push_back(canonicalizeAccessPath(path));
          origins.StaticStorage.insert(origins.StaticStorage.end(),
              preparedStatic.begin() + staticStart, preparedStatic.end());
        }
      }
      return true;
    }
    auto direct = checkedSourcePath(value);
    SymbolInfo *current = nullptr;
    if (direct.RootID) CurrentScope->findSymbolByID(direct.RootID, current);
    auto path = canonicalizeAccessPath(direct);
    if ((!current || !current->CurrentReferenceTargets) && path.RootID) {
      CurrentScope->findSymbolByID(path.RootID, current);
      direct = path;
    }
    if (current && current->CurrentReferenceTargets) {
      if (usedCurrentReference) *usedCurrentReference = true;
      if (current->CurrentReferenceTargets->empty()) return false;
      if (current->CurrentReferenceTargets->size() > 1) {
        for (auto target : *current->CurrentReferenceTargets) {
          target.Projections.insert(target.Projections.end(), direct.Projections.begin(),
                                    direct.Projections.end());
          result.push_back(target);
        }
        return true;
      }
      path = current->CurrentReferenceTargets->front();
      path.Projections.insert(path.Projections.end(), direct.Projections.begin(),
                              direct.Projections.end());
    }
    if (!path) return false;
    SymbolInfo *binding = nullptr;
    Scope *scope = nullptr;
    std::string name;
    if (path.RootID) {
      for (Scope *owner = CurrentScope; owner && !binding; owner = owner->Parent) {
        for (auto &[key, info] : owner->Symbols) {
          if (info.SymbolID != path.RootID) continue;
          binding = &info;
          scope = owner;
          name = key;
          break;
        }
      }
    } else {
      CurrentScope->findVariableWithDerefScope(path.RootName, binding, name, scope);
    }
    if (!binding || !binding->TypeObj)
      return false;
    const bool invalidated = m_ReturnSourceInvalidatedRoots.count(binding->SymbolID);
    const auto bindingOwnership = queryExplicitCedeStage0OwnershipReadOnly(binding->TypeObj);
    bool borrowedBinding = (bindingOwnership &&
        *bindingOwnership == ValueOwnership::BorrowedView) || hasBorrowedValueFields(binding->TypeObj);
    if (auto shape = std::dynamic_pointer_cast<ShapeType>(binding->TypeObj);
        shape && shape->Decl) {
      std::map<std::string, std::shared_ptr<Type>> substitutions;
      if (shape->GenericArgs.size() == shape->Decl->GenericParams.size()) {
        for (size_t i = 0; i < shape->GenericArgs.size(); ++i)
          substitutions[shape->Decl->GenericParams[i].Name] = shape->GenericArgs[i];
      }
      for (const auto &field : shape->Decl->Members) {
        auto fieldType = getPhysicalType(field);
        if (fieldType && !substitutions.empty())
          fieldType = fieldType->substitute(substitutions);
        auto type = resolveExplicitCedeStage0TypeReadOnly(fieldType);
        auto ownership = queryExplicitCedeStage0OwnershipReadOnly(type);
        borrowedBinding |= type && !type->isRawPointer() && ownership &&
                           *ownership == ValueOwnership::BorrowedView;
      }
    }
    if (!path.Projections.empty()) {
      // Selecting an owned field does not inherit a sibling's borrowed data.
      // Storage borrows (handled above) still follow their actual container.
      auto selectedType = value->ResolvedType ? value->ResolvedType
          : queryExplicitCedeStage0NonCallType(value, nullptr);
      borrowedBinding = hasBorrowedValueFields(selectedType);
    }
    auto *declaration = binding->ASTPtr
        ? dynamic_cast<VariableDecl *>(static_cast<ASTNode *>(binding->ASTPtr))
        : nullptr;
    // Only a checked local initializer can prove static storage. Globals,
    // type names and absence of dependency metadata are never witnesses.
    if (!invalidated && declaration && declaration->Init && declaration->Init->ResolvedType &&
        !binding->IsFunctionParameter && scope && scope->Depth > 0 &&
        visiting.insert(binding->SymbolID).second) {
      std::vector<AccessPath> roots;
      const size_t previousStaticCount = preparedStatic.size();
      const size_t previousStorageCount = preparedStorage.size();
      const bool initializerComplete = visit(declaration->Init.get(), roots);
      if (initializerComplete &&
          ((preparedStatic.size() > previousStaticCount && roots.empty()) ||
           (!roots.empty() && (borrowedBinding || binding->TypeObj->isRawPointer() ||
                              binding->TypeObj->isAddrType() ||
                              binding->TypeObj->isOAddrType())))) {
        for (auto &root : roots) {
          // Carried dependencies already name storage. A value projection
          // such as parsed.rest is not a field of the referenced byte buffer.
          if (!borrowedBinding)
            root.Projections.insert(root.Projections.end(), path.Projections.begin(),
                                    path.Projections.end());
          result.push_back(canonicalizeAccessPath(root));
        }
        visiting.erase(binding->SymbolID);
        return true;
      }
      preparedStatic.resize(previousStaticCount);
      preparedStorage.resize(previousStorageCount);
      visiting.erase(binding->SymbolID);
    }
    // A numeric address or an untraced local raw pointer supplies no lifetime
    // proof. A formal raw identity remains a symbolic boundary input, never a
    // static-storage witness or independent owner.
    if (binding->TypeObj->isAddrType() || binding->TypeObj->isOAddrType() ||
        (binding->TypeObj->isRawPointer() && !binding->IsFunctionParameter))
      return false;
    AccessPath origin = binding->BorrowedPath;
    if (!origin && !binding->BorrowedFrom.empty())
      origin = makeAccessPath(binding->BorrowedFrom);
    if (origin) {
      if (m_ReturnSourceUnknownRoots.count(binding->SymbolID)) return false;
      origin.Projections.insert(origin.Projections.end(), path.Projections.begin(),
                                path.Projections.end());
      path = canonicalizeAccessPath(origin);
    } else if (borrowedBinding && !binding->LifeDependencySet.empty()) {
      if (m_ReturnSourceUnknownRoots.count(binding->SymbolID)) return false;
      for (const auto &dependency : binding->LifeDependencySet) {
        auto dependentPath = makeAccessPath(dependency);
        if (!dependentPath || dependentPath.RootID == binding->SymbolID) continue;
        result.push_back(canonicalizeAccessPath(dependentPath));
      }
      if (!result.empty()) return true;
    }
    result.push_back(path);
    return true;
  };
  if (!visit(expression, preparedPaths)) return false;
  paths.insert(paths.end(), preparedPaths.begin(), preparedPaths.end());
  if (staticStorage)
    staticStorage->insert(staticStorage->end(), preparedStatic.begin(), preparedStatic.end());
  if (addressedStorage)
    addressedStorage->insert(addressedStorage->end(), preparedStorage.begin(), preparedStorage.end());
  if (fields) *fields = std::move(preparedFields);
  return true;
}

bool Sema::collectActualBindingReferents(
    Expr *expression, std::vector<AccessPath> &paths,
    std::vector<SourceLocation> *staticStorage,
    std::map<std::string, ActualReturnFieldOrigins> *fields) {
  auto *surface = stage0SurfaceSource(expression);
  if (auto *unwrap = dynamic_cast<UnwrapPropagationExpr *>(surface)) {
    // Only the normally checked success value is delivered to this binding.
    // The selected call's mapped dependencies conservatively bound that value;
    // they are not the enclosing function's declared dependency ceiling.
    auto type = unwrap->ResolvedType;
    if (!type || type->isReference() || type->isRawPointer() ||
        queryExplicitCedeStage0OwnershipReadOnly(type) != ValueOwnership::BorrowedView)
      return false;
    auto *call = dynamic_cast<CallExpr *>(unwrap->Base.get());
    auto *method = dynamic_cast<MethodCallExpr *>(unwrap->Base.get());
    if ((!call || !call->ResolvedFn) && (!method || !method->ResolvedFn))
      return false;
    return collectActualReturnReferents(unwrap->Base.get(), paths, staticStorage);
  }
  return collectActualReturnReferents(expression, paths, staticStorage,
                                     nullptr, nullptr, fields);
}

bool Sema::safeBorrowFreeType(const std::shared_ptr<Type> &input) {
  std::set<const ShapeDecl *> active;
  std::function<bool(const std::shared_ptr<Type> &)> visit =
      [&](const std::shared_ptr<Type> &candidate) -> bool {
    auto type = candidate ? resolveExplicitCedeStage0TypeReadOnly(candidate) : nullptr;
    if (hasCanonicalOwningStringStorage(type)) return true;
    if (!type || type->isUnknown() || type->isUninit() ||
        type->isReference() || type->isSlice() || type->isFunction() ||
        type->isDynFn()) return false;
    if (auto outcome = std::dynamic_pointer_cast<MissOutcomeType>(type))
      return visit(outcome->PayloadType);
    // A raw address is not a safe borrow of its pointee. This says nothing
    // about allocation ownership or the safety of dereferencing that address.
    if (type->isRawPointer()) return true;
    if (type->isNullType()) return true;
    if (type->isBoolean() || type->isInteger() || type->isFloatingPoint() ||
        type->isUnit() || type->isAddrType() || type->isOAddrType()) return true;
    if (type->isUniquePtr() || type->isSharedPtr())
      return visit(type->getPointeeType());
    if (type->isArray()) return visit(type->getArrayElementType());
    if (!type->isShape() &&
        queryExplicitCedeStage0OwnershipReadOnly(type) ==
            ValueOwnership::BorrowedView)
      return false; // A borrowed descriptor has no user destructor.
    auto shape = std::dynamic_pointer_cast<ShapeType>(type->getSoulType());
    auto *decl = shape ? shape->Decl : nullptr;
    if (!decl || !decl->GenericParams.empty() || !active.insert(decl).second)
      return false;
    bool closed = true;
    if (decl->InstantiationTemplate)
      for (const auto &argument : decl->InstantiationArgs)
        closed &= visit(argument);
    for (const auto &member : decl->Members) {
      if (decl->Kind == ShapeKind::Enum && !member.SubMembers.empty()) {
        for (const auto &payload : member.SubMembers)
          closed &= visit(getPhysicalType(payload));
      } else if (!member.IsUnitVariant) {
        closed &= visit(getPhysicalType(member));
      }
    }
    active.erase(decl);
    return closed;
  };
  return visit(input);
}

bool Sema::dropMayReadExternalValue(const std::shared_ptr<Type> &input) {
  std::set<const ShapeDecl *> active;
  std::function<bool(const std::shared_ptr<Type> &)> visit =
      [&](const std::shared_ptr<Type> &candidate) -> bool {
    auto type = candidate ? resolveExplicitCedeStage0TypeReadOnly(candidate)
                          : nullptr;
    if (!type || type->isUnknown() || type->isUninit()) return true;
    if (auto outcome = std::dynamic_pointer_cast<MissOutcomeType>(type))
      return visit(outcome->PayloadType);
    if (hasCanonicalOwningStringStorage(type) || type->isReference() ||
        type->isRawPointer() || type->isSlice() || type->isBoolean() ||
        type->isInteger() || type->isFloatingPoint() || type->isUnit() ||
        type->isAddrType() || type->isOAddrType()) return false;
    if (type->isUniquePtr() || type->isSharedPtr())
      return visit(type->getPointeeType());
    if (type->isArray()) return visit(type->getArrayElementType());
    auto shape = std::dynamic_pointer_cast<ShapeType>(type->getSoulType());
    auto *decl = shape ? shape->Decl : nullptr;
    if (!decl) return true;
    if (!active.insert(decl).second) return true;
    std::map<std::string, std::shared_ptr<Type>> substitutions;
    const auto &arguments = shape->GenericArgs.empty()
        ? decl->InstantiationArgs : shape->GenericArgs;
    for (size_t index = 0;
         index < arguments.size() && index < decl->GenericParams.size(); ++index)
      substitutions[decl->GenericParams[index].Name] = arguments[index];
    bool nestedDropCanRead = false;
    for (const auto &argument : arguments)
      nestedDropCanRead |= visit(argument);
    bool directBorrowField = false;
    auto inspectField = [&](const ShapeMember &field) {
      auto fieldType = getPhysicalType(field);
      if (fieldType && !substitutions.empty())
        fieldType = fieldType->substitute(substitutions);
      if (!fieldType || fieldType->isRawPointer()) return;
      directBorrowField |= !safeBorrowFreeType(fieldType);
      nestedDropCanRead |= visit(fieldType);
    };
    for (const auto &field : decl->Members) {
      if (field.IsUnitVariant) continue;
      if (decl->Kind == ShapeKind::Enum && !field.SubMembers.empty()) {
        for (const auto &payload : field.SubMembers) inspectField(payload);
      } else {
        inspectField(field);
      }
    }
    active.erase(decl);
    bool destructorCanRead = decl->HasExplicitDrop;
    if (destructorCanRead && decl->ResolvedDestructor &&
        decl->ResolvedDestructor->Body) {
      if (auto *body = dynamic_cast<BlockStmt *>(
              decl->ResolvedDestructor->Body.get());
          body && body->Statements.empty())
        destructorCanRead = false;
    }
    return nestedDropCanRead || (destructorCanRead && directBorrowField);
  };
  return visit(input);
}

std::optional<std::set<AccessPath>>
Sema::externalValueDependencies(Expr *value) {
  if (!value) return std::nullopt;
  // A complete value whose type cannot carry a safe borrow has no external
  // lifetime obligation, even when its source is a tracked mutable formal.
  if (safeBorrowFreeType(value->ResolvedType))
    return std::set<AccessPath>{};
  if (value->ExternalValueDependencies)
    return value->ExternalValueDependencies;
  if (value->ExternalValueTracked)
    return std::nullopt;
  if (auto *cede = dynamic_cast<CedeExpr *>(value))
    return externalValueDependencies(cede->Value.get());
  if (auto *unsafe = dynamic_cast<UnsafeExpr *>(value))
    return externalValueDependencies(unsafe->Expression.get());
  if (auto *cast = dynamic_cast<CastExpr *>(value);
      cast && cast->Kind == CastKind::Ascription)
    return externalValueDependencies(cast->Expression.get());
  if (dynamic_cast<UnwrapPropagationExpr *>(value)) {
    std::vector<AccessPath> selected;
    std::vector<SourceLocation> staticStorage;
    if (!collectActualBindingReferents(value, selected, &staticStorage))
      return std::nullopt;
    std::set<AccessPath> result;
    for (auto source : selected) {
      source = canonicalizeAccessPath(source);
      SymbolInfo *binding = nullptr;
      if (!source.RootID || !CurrentScope->findSymbolByID(source.RootID, binding) ||
          !binding)
        return std::nullopt;
      result.insert(std::move(source));
    }
    if (!result.empty() || !staticStorage.empty()) return result;
    return std::nullopt;
  }
  if (auto *index = dynamic_cast<ArrayIndexExpr *>(value);
      m_InUnsafeContext && index && index->Array &&
      index->Array->ResolvedType && index->Array->ResolvedType->isRawPointer()) {
    // Unsafe code may move a complete logical element out of a raw slot.
    // The slot address is not the element's external owner. Its containing
    // value's declared external sources remain the safe-interface boundary.
    const auto storage = canonicalizeAccessPath(makeAccessPath(index->Array.get()));
    SymbolInfo *carrier = nullptr;
    if (storage.RootID &&
        CurrentScope->findSymbolByID(storage.RootID, carrier) && carrier)
      return carrier->ExternalValueDependencies;
    return std::nullopt;
  }
  if (auto *member = dynamic_cast<MemberExpr *>(value);
      member && !safeBorrowFreeType(value->ResolvedType)) {
    // A selected field can contain any external borrow carried by the whole
    // value. Keep the superset through extraction; removing unrelated field
    // sources is a separate precision problem. In particular, a moved
    // payload must not acquire a dependency on the retired record slot.
    auto parent = externalValueDependencies(member->Object.get());
    const auto objectPath = canonicalizeAccessPath(makeAccessPath(member->Object.get()));
    const bool symbolicWholeValue = parent && objectPath.RootID &&
        std::any_of(parent->begin(), parent->end(), [&](const AccessPath &source) {
          return source.RootID == objectPath.RootID &&
              !source.Projections.empty() &&
              source.Projections.back().Kind == AccessProjectionKind::ExternalValue;
        });
    // A formal's symbolic whole-value source is not the source of every
    // selected field. Let the ordinary projection mapper resolve that field.
    if (member->Object->ExternalValueTracked && !symbolicWholeValue) {
      value->ExternalValueTracked = true;
      value->ExternalValueDependencies = parent;
      return parent;
    }
  }
  if (auto *call = dynamic_cast<CallExpr *>(value);
      call && call->ResolvedShape &&
      call->ResolvedShape->Kind == ShapeKind::Enum &&
      call->MatchedMemberIdx >= 0 &&
      size_t(call->MatchedMemberIdx) < call->ResolvedShape->Members.size()) {
    const auto &variant =
        call->ResolvedShape->Members[call->MatchedMemberIdx];
    const size_t count = variant.IsUnitVariant ? 0 :
        variant.SubMembers.empty() ? 1 : variant.SubMembers.size();
    if (count != call->Args.size()) return std::nullopt;
    std::set<AccessPath> result;
    for (size_t index = 0; index < count; ++index) {
      auto type = getPhysicalType(variant.SubMembers.empty()
                                      ? variant : variant.SubMembers[index]);
      if (safeBorrowFreeType(type)) continue;
      auto payload = externalValueDependencies(call->Args[index].get());
      if (!payload) return std::nullopt;
      result.insert(payload->begin(), payload->end());
    }
    return result;
  }
  if (auto *variable = dynamic_cast<VariableExpr *>(value);
      variable && variable->ResolvedBindingID) {
    SymbolInfo *binding = nullptr;
    if (!CurrentScope->findSymbolByID(variable->ResolvedBindingID, binding) ||
        !binding) return std::nullopt;
    value->ExternalValueTracked = binding->ExternalValueTracked;
    if (binding->ExternalValueDependencies)
      return binding->ExternalValueDependencies;
    if (binding->ExternalValueTracked)
      return std::nullopt;
  }
  if (value->KnownNullRawStorageType)
    return std::set<AccessPath>{};
  std::vector<AccessPath> origins;
  std::vector<SourceLocation> staticStorage;
  if (collectActualReturnReferents(value, origins, &staticStorage) &&
      (!origins.empty() || !staticStorage.empty())) {
    std::set<AccessPath> result;
    for (auto origin : origins) {
      origin = canonicalizeAccessPath(origin);
      SymbolInfo *binding = nullptr;
      if (!origin.RootID || !origin.RootLoc.isValid() ||
          !CurrentScope->findSymbolByID(origin.RootID, binding) || !binding)
        return std::nullopt;
      result.insert(std::move(origin));
    }
    return result;
  }
  if (safeBorrowFreeType(value->ResolvedType))
    return std::set<AccessPath>{};
  return std::nullopt;
}

bool Sema::retainExternalValueBorrows(
    SymbolInfo *holder, const std::set<AccessPath> &sources, ASTNode *site) {
  if (!site) return false;
  if (!holder || !holder->SymbolID) {
    error(site, DiagID::ERR_SEMA_BINDING_TRANSFER_REJECTED,
          "ExternalValueHolderIdentityUnavailable");
    return false;
  }
  if (holder->TypeObj && holder->TypeObj->isReference()) {
    // Direct references already own an exact PAL loan. The carrier ledger is
    // for complete values that hide a borrow behind their value boundary.
    PALCheckerState.releaseCarrierBorrows(holder->SymbolID);
    return true;
  }
  std::optional<size_t> retainingLevels;
  int holderScopeDepth = 0;
  for (Scope *scope = CurrentScope; scope; scope = scope->Parent) {
    for (const auto &[name, info] : scope->Symbols)
      if (info.SymbolID == holder->SymbolID) {
        retainingLevels = static_cast<size_t>(CurrentScope->Depth - scope->Depth);
        holderScopeDepth = scope->Depth;
        break;
      }
    if (retainingLevels) break;
  }
  if (!retainingLevels) {
    error(site, DiagID::ERR_SEMA_BINDING_TRANSFER_REJECTED,
          "ExternalValueHolderIdentityUnavailable");
    return false;
  }
  std::set<AccessPath> concreteSources;
  for (const auto &source : sources) {
    const bool symbolicExternal = std::any_of(
        source.Projections.begin(), source.Projections.end(),
        [](const AccessProjection &projection) {
          return projection.Kind == AccessProjectionKind::ExternalValue;
        });
    if (!symbolicExternal) {
      if (!source.RootID) {
        error(site, DiagID::ERR_SEMA_BINDING_TRANSFER_REJECTED,
              "ExternalValueDependencyIdentityUnavailable");
        return false;
      }
      concreteSources.insert(source);
    }
  }
  // `formal.external` is an interface parameter, not a borrow of the
  // formal's physical fields. Calls map it to concrete binding identities.
  if (auto conflict = PALCheckerState.replaceCarrierBorrows(
          holder->SymbolID, concreteSources, *retainingLevels,
          holderScopeDepth,
          !concreteSources.empty() && dropMayReadExternalValue(holder->TypeObj),
          site->Loc)) {
    error(site, DiagID::ERR_BORROW_MUT, conflict->displayPath());
    recordPALConflict(site, PALOperationClass::SharedPayloadBorrow,
                      conflict->Path, *conflict);
    return false;
  }
  return true;
}

void Sema::collectConsumingExpressionDependencies(
    Expr *expr, std::set<std::string> &deps, bool &hasUnknownSource,
    bool isCededBySignature) {
  if (!expr) return;
  bool isCede = isCededBySignature;
  while (expr) {
    if (auto *cede = dynamic_cast<CedeExpr *>(expr)) {
      isCede = true;
      expr = cede->Value.get();
    }
    else if (auto *cast = dynamic_cast<CastExpr *>(expr))
      expr = cast->Expression.get();
    else if (auto *unsafe = dynamic_cast<UnsafeExpr *>(expr))
      expr = unsafe->Expression.get();
    else if (auto *postfix = dynamic_cast<PostfixExpr *>(expr))
      expr = postfix->LHS.get();
    else if (auto *bin = dynamic_cast<BinaryExpr *>(expr);
             bin && bin->Op == "=")
      expr = bin->RHS.get();
    else
      break;
  }
  if (!expr) return;

  auto recordBorrowTargetDeps = [&](Expr *target) {
    while (target) {
      if (auto *cast = dynamic_cast<CastExpr *>(target))
        target = cast->Expression.get();
      else if (auto *unsafe = dynamic_cast<UnsafeExpr *>(target))
        target = unsafe->Expression.get();
      else if (auto *postfix = dynamic_cast<PostfixExpr *>(target))
        target = postfix->LHS.get();
      else
        break;
    }
    if (!target) return;
    Expr *rootExpr = target;
    while (auto *mem = dynamic_cast<MemberExpr *>(rootExpr))
      rootExpr = mem->Object.get();
    while (auto *idx = dynamic_cast<ArrayIndexExpr *>(rootExpr))
      rootExpr = idx->Array.get();
    if (auto *var = dynamic_cast<VariableExpr *>(rootExpr)) {
      SymbolInfo *binding = nullptr;
      std::string actualName;
      Scope *owner = nullptr;
      bool found = false;
      if (var->ResolvedBindingID &&
          CurrentScope->findSymbolByID(var->ResolvedBindingID, binding) &&
          binding) {
        CurrentScope->findVariableWithDerefScope(var->Name, binding, actualName,
                                                 owner);
        found = true;
      } else if (CurrentScope->findVariableWithDerefScope(
                     var->Name, binding, actualName, owner) &&
                 binding) {
        found = true;
      }
      if (found && binding) {
        size_t before = deps.size();
        deps.insert(binding->LifeDependencySet.begin(),
                    binding->LifeDependencySet.end());
        for (const auto &kv : binding->FieldDependencySet)
          deps.insert(kv.second.begin(), kv.second.end());
        if (deps.size() == before && !binding->BorrowedFrom.empty())
          deps.insert(binding->BorrowedFrom);
        if (deps.size() == before && owner && owner->Depth > 0 &&
            (binding->IsDeclaredVariable || binding->IsFunctionParameter)) {
          deps.insert(actualName.empty() ? var->Name : actualName);
        }
        return;
      }
    }
    collectConsumingExpressionDependencies(target, deps, hasUnknownSource,
                                           false);
  };

  if (auto *unary = dynamic_cast<UnaryExpr *>(expr)) {
    if (unary->Op == TokenType::Ampersand) {
      recordBorrowTargetDeps(unary->RHS.get());
      return;
    }
    if (unary->Op == TokenType::Caret || unary->Op == TokenType::Tilde ||
        unary->Op == TokenType::Star) {
      collectConsumingExpressionDependencies(unary->RHS.get(), deps,
                                             hasUnknownSource, isCede);
      return;
    }
  }
  if (auto *addrOf = dynamic_cast<AddressOfExpr *>(expr)) {
    recordBorrowTargetDeps(addrOf->Expression.get());
    return;
  }

  if (expr->ResolvedType &&
      !expr->ResolvedType->isPointer() &&
      !expr->ResolvedType->isSmartPointer() &&
      !expr->ResolvedType->isReference() &&
      (expr->ResolvedType->isInteger() ||
       expr->ResolvedType->isFloatingPoint() ||
       expr->ResolvedType->isBoolean() ||
       expr->ResolvedType->isUnit() ||
       expr->ResolvedType->isVoid())) {
    return;
  }
  if (isCede && expr->ResolvedType && !canCarryLifetime(expr->ResolvedType)) {
    return;
  }

  if (isCede && dynamic_cast<ArrayIndexExpr *>(expr)) {
    // Moving an element out of an array/container does not borrow the container.
    return;
  }

  if (auto *var = dynamic_cast<VariableExpr *>(expr)) {
    SymbolInfo *binding = nullptr;
    std::string actualName;
    Scope *owner = nullptr;
    if (var->ResolvedBindingID && CurrentScope->findSymbolByID(var->ResolvedBindingID, binding) && binding) {
      size_t before = deps.size();
      deps.insert(binding->LifeDependencySet.begin(), binding->LifeDependencySet.end());
      for (const auto &kv : binding->FieldDependencySet) {
        deps.insert(kv.second.begin(), kv.second.end());
      }
      if (deps.size() == before && !binding->BorrowedFrom.empty())
        deps.insert(binding->BorrowedFrom);
      bool isScalar = binding->TypeObj &&
          (binding->TypeObj->isInteger() || binding->TypeObj->isFloatingPoint() ||
           binding->TypeObj->isBoolean() || binding->TypeObj->isUnit() || binding->TypeObj->isVoid());
      bool isPureTask = binding->TypeObj &&
          (binding->TypeObj->getSoulName().rfind("TaskHandle", 0) == 0 ||
           isTaskScopeType(binding->TypeObj) ||
           taskResultType(binding->TypeObj) != nullptr);
      std::string lookupName = var->Name;
      bool isBorrowedParam = binding->IsFunctionParameter && binding->TypeObj &&
                             isBorrowLikeType(binding->TypeObj);
      if ((!isCede || isBorrowedParam) && deps.size() == before && !isScalar &&
          !isPureTask &&
          CurrentScope->findVariableWithDerefScope(lookupName, binding,
                                                   actualName, owner) &&
          owner && owner->Depth > 0 &&
          (binding->IsDeclaredVariable || binding->IsFunctionParameter)) {
        deps.insert(actualName.empty() ? lookupName : actualName);
      }
    } else if (CurrentScope->findVariableWithDerefScope(var->Name, binding, actualName, owner) && binding) {
      size_t before = deps.size();
      deps.insert(binding->LifeDependencySet.begin(), binding->LifeDependencySet.end());
      for (const auto &kv : binding->FieldDependencySet) {
        deps.insert(kv.second.begin(), kv.second.end());
      }
      if (deps.size() == before && !binding->BorrowedFrom.empty())
        deps.insert(binding->BorrowedFrom);
      bool isScalar = binding->TypeObj &&
          (binding->TypeObj->isInteger() || binding->TypeObj->isFloatingPoint() ||
           binding->TypeObj->isBoolean() || binding->TypeObj->isUnit() || binding->TypeObj->isVoid());
      bool isPureTask = binding->TypeObj &&
          (binding->TypeObj->getSoulName().rfind("TaskHandle", 0) == 0 ||
           isTaskScopeType(binding->TypeObj) ||
           taskResultType(binding->TypeObj) != nullptr);
      bool isBorrowedParam = binding->IsFunctionParameter && binding->TypeObj &&
                             isBorrowLikeType(binding->TypeObj);
      if ((!isCede || isBorrowedParam) && deps.size() == before && !isScalar &&
          !isPureTask && owner && owner->Depth > 0 &&
          (binding->IsDeclaredVariable || binding->IsFunctionParameter)) {
        deps.insert(actualName.empty() ? var->Name : actualName);
      }
    } else {
      hasUnknownSource = true;
    }
    return;
  }

  if (auto *init = dynamic_cast<InitStructExpr *>(expr)) {
    deps.insert(init->LifeDependencies.begin(), init->LifeDependencies.end());
    for (const auto &member : init->Members) {
      collectConsumingExpressionDependencies(member.second.get(), deps, hasUnknownSource);
    }
    return;
  }

  if (auto *record = dynamic_cast<AnonymousRecordExpr *>(expr)) {
    deps.insert(record->LifeDependencies.begin(), record->LifeDependencies.end());
    for (const auto &field : record->Fields) {
      collectConsumingExpressionDependencies(field.second.get(), deps, hasUnknownSource);
    }
    return;
  }

  if (auto *call = dynamic_cast<CallExpr *>(expr)) {
    if (call->ResolvedShape) {
      for (const auto &arg : call->Args) {
        collectConsumingExpressionDependencies(arg.get(), deps, hasUnknownSource);
      }
      auto extDeps = externalValueDependencies(call);
      if (extDeps) {
        for (const auto &p : *extDeps)
          deps.insert(p.toLegacyString());
      }
      return;
    }
    if (call->ResolvedFn) {
      for (const auto &route : call->ResolvedFn->ReturnContract.Routes) {
        if (route.Target.Kind == ReturnDependencyTargetKind::ReturnValue) {
          for (const auto &src : route.Sources) {
            for (size_t i = 0; i < call->ResolvedFn->Args.size() && i < call->Args.size(); ++i) {
              if (Type::stripMorphology(call->ResolvedFn->Args[i].Name) == Type::stripMorphology(src.Root)) {
                collectConsumingExpressionDependencies(
                    call->Args[i].get(), deps, hasUnknownSource,
                    call->ResolvedFn->Args[i].IsCeded);
              }
            }
          }
        }
      }
      for (const auto &dep : call->ResolvedFn->LifeDependencies) {
        std::string depRoot = Type::stripMorphology(extractPathRoot(dep));
        for (size_t i = 0; i < call->ResolvedFn->Args.size() && i < call->Args.size(); ++i) {
          if (Type::stripMorphology(call->ResolvedFn->Args[i].Name) == depRoot) {
            collectConsumingExpressionDependencies(
                call->Args[i].get(), deps, hasUnknownSource,
                call->ResolvedFn->Args[i].IsCeded);
          }
        }
      }
      if (call->ResolvedFn->Effect == EffectKind::Async) {
        for (size_t i = 0; i < call->ResolvedFn->Args.size() && i < call->Args.size(); ++i) {
          bool isCallableSelfWithoutExplicitDep =
              (i == 0 &&
               Type::stripMorphology(call->ResolvedFn->Args[0].Name) == "self" &&
               call->ResolvedFn->LifeDependencies.empty());
          collectConsumingExpressionDependencies(
              call->Args[i].get(), deps, hasUnknownSource,
              call->ResolvedFn->Args[i].IsCeded ||
                  isCallableSelfWithoutExplicitDep);
        }
      }
    } else {
      hasUnknownSource = true;
    }
    auto extDeps = externalValueDependencies(call);
    if (extDeps) {
      for (const auto &p : *extDeps)
        deps.insert(p.toLegacyString());
    }
    return;
  }

  if (auto *method = dynamic_cast<MethodCallExpr *>(expr)) {
    bool selfCeded = method->ResolvedFn && !method->ResolvedFn->Args.empty() &&
                     method->ResolvedFn->Args[0].IsCeded;
    collectConsumingExpressionDependencies(
        method->Object.get(), deps, hasUnknownSource, selfCeded);
    for (size_t i = 0; i < method->Args.size(); ++i) {
      bool argCeded = method->ResolvedFn &&
                      (i + 1) < method->ResolvedFn->Args.size() &&
                      method->ResolvedFn->Args[i + 1].IsCeded;
      collectConsumingExpressionDependencies(
          method->Args[i].get(), deps, hasUnknownSource, argCeded);
    }
    auto extDeps = externalValueDependencies(method);
    if (extDeps) {
      for (const auto &p : *extDeps)
        deps.insert(p.toLegacyString());
    }
    return;
  }

  if (auto *arr = dynamic_cast<ArrayExpr *>(expr)) {
    for (const auto &elem : arr->Elements)
      collectConsumingExpressionDependencies(elem.get(), deps, hasUnknownSource);
    return;
  }

  if (auto *idx = dynamic_cast<ArrayIndexExpr *>(expr)) {
    collectConsumingExpressionDependencies(idx->Array.get(), deps, hasUnknownSource);
    return;
  }

  if (auto *member = dynamic_cast<MemberExpr *>(expr)) {
    bool isPureTaskMember = member->ResolvedType &&
        (member->ResolvedType->getSoulName().rfind("TaskHandle", 0) == 0 ||
         isTaskScopeType(member->ResolvedType) ||
         taskResultType(member->ResolvedType) != nullptr);
    if (auto *var = dynamic_cast<VariableExpr *>(member->Object.get())) {
      SymbolInfo *sym = nullptr;
      std::string actualName;
      if (CurrentScope && CurrentScope->findVariableWithDeref(var->Name, sym, actualName) && sym) {
        auto it = sym->FieldDependencySet.find(member->Member);
        if (it == sym->FieldDependencySet.end()) {
          it = sym->FieldDependencySet.find(Type::stripMorphology(member->Member));
        }
        if (it != sym->FieldDependencySet.end()) {
          deps.insert(it->second.begin(), it->second.end());
          if (!sym->IsReference()) {
            return;
          }
        }
        if (isPureTaskMember) {
          if (sym->IsReference() || !sym->BorrowedFrom.empty()) {
            deps.insert(sym->BorrowedFrom);
          }
          deps.insert(sym->LifeDependencySet.begin(), sym->LifeDependencySet.end());
          return;
        }
      }
    }
    collectConsumingExpressionDependencies(
        member->Object.get(), deps, hasUnknownSource, isCede);
    return;
  }

  auto extDeps = externalValueDependencies(expr);
  if (extDeps) {
    for (const auto &p : *extDeps)
      deps.insert(p.toLegacyString());
  } else if (expr->ExternalValueTracked) {
    hasUnknownSource = true;
  }
}

bool Sema::checkSafeTaskConsumerBodyHelper(
    ASTNode *node, std::set<std::string> &trackedVars,
    const std::string &allowedSelfReceiver) {
  if (!node) return true;

  auto exprReferencesTracked = [&](Expr *e) -> bool {
    if (!e) return false;
    std::function<bool(ASTNode *)> rec = [&](ASTNode *n) -> bool {
      if (!n) return false;
      if (auto *v = dynamic_cast<VariableExpr *>(n)) {
        return trackedVars.count(Type::stripMorphology(v->Name)) > 0;
      }
      if (auto *c = dynamic_cast<CedeExpr *>(n)) return rec(c->Value.get());
      if (auto *p = dynamic_cast<PassExpr *>(n)) return rec(p->Value.get());
      if (auto *c = dynamic_cast<CastExpr *>(n)) return rec(c->Expression.get());
      if (auto *u = dynamic_cast<UnsafeExpr *>(n)) return rec(u->Expression.get());
      if (auto *a = dynamic_cast<AddressOfExpr *>(n)) return rec(a->Expression.get());
      if (auto *d = dynamic_cast<DereferenceExpr *>(n)) return rec(d->Expression.get());
      if (auto *u = dynamic_cast<UnaryExpr *>(n)) return rec(u->RHS.get());
      if (auto *b = dynamic_cast<BinaryExpr *>(n)) return rec(b->LHS.get()) || rec(b->RHS.get());
      if (auto *p = dynamic_cast<PostfixExpr *>(n)) return rec(p->LHS.get());
      if (auto *u = dynamic_cast<UnwrapPropagationExpr *>(n)) return rec(u->Base.get());
      if (auto *m = dynamic_cast<MemberExpr *>(n)) return rec(m->Object.get());
      if (auto *mc = dynamic_cast<MethodCallExpr *>(n)) {
        if (rec(mc->Object.get())) return true;
        for (const auto &arg : mc->Args) if (rec(arg.get())) return true;
        return false;
      }
      if (auto *call = dynamic_cast<CallExpr *>(n)) {
        for (const auto &arg : call->Args) if (rec(arg.get())) return true;
        return false;
      }
      if (auto *init = dynamic_cast<InitStructExpr *>(n)) {
        for (const auto &m : init->Members) if (rec(m.second.get())) return true;
        return false;
      }
      if (auto *recExpr = dynamic_cast<AnonymousRecordExpr *>(n)) {
        for (const auto &f : recExpr->Fields) if (rec(f.second.get())) return true;
        return false;
      }
      if (auto *arr = dynamic_cast<ArrayExpr *>(n)) {
        for (const auto &el : arr->Elements) if (rec(el.get())) return true;
        return false;
      }
      if (auto *ra = dynamic_cast<RepeatedArrayExpr *>(n)) {
        return rec(ra->Value.get()) || rec(ra->Count.get());
      }
      if (auto *idx = dynamic_cast<ArrayIndexExpr *>(n)) {
        if (rec(idx->Array.get())) return true;
        for (const auto &i : idx->Indices) if (rec(i.get())) return true;
        return false;
      }
      if (auto *rt = dynamic_cast<RawTakeExpr *>(n)) return rec(rt->Slot.get());
      if (auto *al = dynamic_cast<AllocExpr *>(n)) {
        return rec(al->Initializer.get()) || rec(al->ArraySize.get());
      }
      if (auto *ne = dynamic_cast<NewExpr *>(n)) {
        return rec(ne->Initializer.get()) || rec(ne->ArraySize.get());
      }
      if (auto *ai = dynamic_cast<ArrayInitExpr *>(n)) {
        return rec(ai->Initializer.get()) || rec(ai->ArraySize.get());
      }
      if (auto *sp = dynamic_cast<SpreadExpr *>(n)) return rec(sp->Base.get());
      if (auto *el = dynamic_cast<ElisionExpr *>(n)) return rec(el->Target.get());
      if (auto *brk = dynamic_cast<BreakExpr *>(n)) return rec(brk->Value.get());
      if (auto *st = dynamic_cast<StartExpr *>(n)) return rec(st->Expression.get());
      if (auto *aw = dynamic_cast<AwaitExpr *>(n)) return rec(aw->Expression.get());
      if (auto *w = dynamic_cast<WaitExpr *>(n)) return rec(w->Expression.get());
      if (auto *ifE = dynamic_cast<IfExpr *>(n)) {
        return rec(ifE->Condition.get()) || rec(ifE->Then.get()) || rec(ifE->Else.get());
      }
      if (auto *loopE = dynamic_cast<LoopExpr *>(n)) {
        return rec(loopE->Condition.get()) || rec(loopE->Body.get());
      }
      if (auto *forE = dynamic_cast<ForExpr *>(n)) {
        return rec(forE->Collection.get()) || rec(forE->Body.get()) || rec(forE->ElseBody.get());
      }
      if (auto *guardE = dynamic_cast<GuardExpr *>(n)) {
        return rec(guardE->Condition.get()) || rec(guardE->Then.get()) || rec(guardE->Else.get());
      }
      if (auto *me = dynamic_cast<MatchExpr *>(n)) {
        if (rec(me->Target.get())) return true;
        for (const auto &arm : me->Arms) {
          if (rec(arm->Guard.get())) return true;
          if (rec(arm->Body.get())) return true;
        }
        return false;
      }
      if (auto *cl = dynamic_cast<ClosureExpr *>(n)) {
        return rec(cl->Body.get());
      }
      if (auto *blk = dynamic_cast<BlockStmt *>(n)) {
        for (const auto &s : blk->Statements) if (rec(s.get())) return true;
        return false;
      }
      if (auto *ib = dynamic_cast<InitBlockStmt *>(n)) {
        return rec(ib->Body.get());
      }
      if (auto *es = dynamic_cast<ExprStmt *>(n)) return rec(es->Expression.get());
      if (auto *ret = dynamic_cast<ReturnStmt *>(n)) return rec(ret->ReturnValue.get());
      if (auto *vd = dynamic_cast<VariableDecl *>(n)) return rec(vd->Init.get());
      if (auto *dd = dynamic_cast<DestructuringDecl *>(n)) return rec(dd->Init.get());
      if (auto *gb = dynamic_cast<GuardBindStmt *>(n)) {
        return rec(gb->Target.get()) || rec(gb->ElseBody.get());
      }
      if (auto *del = dynamic_cast<DeleteStmt *>(n)) return rec(del->Expression.get());
      if (auto *fr = dynamic_cast<FreeStmt *>(n)) {
        return rec(fr->Expression.get()) || rec(fr->Count.get());
      }
      if (auto *us = dynamic_cast<UnsafeStmt *>(n)) return rec(us->Statement.get());

      // Known leaf literals that cannot reference any variable
      if (dynamic_cast<NumberExpr *>(n) || dynamic_cast<FloatExpr *>(n) ||
          dynamic_cast<BoolExpr *>(n) || dynamic_cast<NullExpr *>(n) ||
          dynamic_cast<NoneExpr *>(n) || dynamic_cast<UnsetExpr *>(n) ||
          dynamic_cast<TodoExpr *>(n) || dynamic_cast<StringExpr *>(n) ||
          dynamic_cast<ViewStringExpr *>(n) || dynamic_cast<CharLiteralExpr *>(n) ||
          dynamic_cast<ContinueExpr *>(n) || dynamic_cast<UnreachableStmt *>(n) ||
          dynamic_cast<ComptimeFieldExpr *>(n) || dynamic_cast<ComptimeReflectExpr *>(n) ||
          dynamic_cast<SizeOfExpr *>(n) || dynamic_cast<MagicExpr *>(n)) {
        return false;
      }

      // Conservative fail-closed for any unhandled node
      return true;
    };
    return rec(e);
  };

  auto unwrapExpr = [](Expr *e) -> Expr * {
    while (e) {
      if (auto *c = dynamic_cast<CedeExpr *>(e)) { e = c->Value.get(); continue; }
      if (auto *p = dynamic_cast<PassExpr *>(e)) { e = p->Value.get(); continue; }
      if (auto *c = dynamic_cast<CastExpr *>(e)) { e = c->Expression.get(); continue; }
      if (auto *u = dynamic_cast<UnsafeExpr *>(e)) { e = u->Expression.get(); continue; }
      break;
    }
    return e;
  };

  // 1. Statements
  if (auto *block = dynamic_cast<BlockStmt *>(node)) {
    for (const auto &stmt : block->Statements) {
      if (!checkSafeTaskConsumerBodyHelper(stmt.get(), trackedVars, allowedSelfReceiver))
        return false;
    }
    return true;
  }

  if (auto *unsafe = dynamic_cast<UnsafeStmt *>(node)) {
    return checkSafeTaskConsumerBodyHelper(unsafe->Statement.get(), trackedVars, allowedSelfReceiver);
  }

  if (auto *initBlock = dynamic_cast<InitBlockStmt *>(node)) {
    return checkSafeTaskConsumerBodyHelper(initBlock->Body.get(), trackedVars, allowedSelfReceiver);
  }

  if (auto *ret = dynamic_cast<ReturnStmt *>(node)) {
    if (ret->ReturnValue && exprReferencesTracked(ret->ReturnValue.get())) {
      Expr *unwrappedRet = unwrapExpr(ret->ReturnValue.get());
      if (auto *retCall = dynamic_cast<CallExpr *>(unwrappedRet)) {
        if (retCall->ResolvedFn && retCall->ResolvedFn->Effect == EffectKind::Async)
          return false;
      }
      if (auto *retMCall = dynamic_cast<MethodCallExpr *>(unwrappedRet)) {
        if (retMCall->ResolvedFn && retMCall->ResolvedFn->Effect == EffectKind::Async)
          return false;
      }
      auto retTy = ret->ReturnValue->ResolvedType;
      if (!retTy || (!isLifetimeCarryingType(retTy) && !retTy->isReference() &&
                     !retTy->isPointer())) {
        return checkSafeTaskConsumerBodyHelper(ret->ReturnValue.get(),
                                               trackedVars, allowedSelfReceiver);
      }
      if (dynamic_cast<AwaitExpr *>(unwrappedRet) ||
          dynamic_cast<WaitExpr *>(unwrappedRet)) {
        if (!retTy || !isTaskLifetimeCarryingType(retTy)) {
          return checkSafeTaskConsumerBodyHelper(
               ret->ReturnValue.get(), trackedVars, allowedSelfReceiver);
        }
      }
      return false;
    }
    return true;
  }

  if (auto *varDecl = dynamic_cast<VariableDecl *>(node)) {
    if (varDecl->Init && exprReferencesTracked(varDecl->Init.get())) {
      Expr *unwrapped = unwrapExpr(varDecl->Init.get());
      if (auto *v = dynamic_cast<VariableExpr *>(unwrapped)) {
        if (trackedVars.count(Type::stripMorphology(v->Name))) {
          trackedVars.insert(Type::stripMorphology(varDecl->Name));
          return true;
        }
      }
      if (!checkSafeTaskConsumerBodyHelper(varDecl->Init.get(), trackedVars,
                                           allowedSelfReceiver))
        return false;
      auto initTy = varDecl->Init->ResolvedType;
      bool producesAsyncTask = false;
      if (auto *c = dynamic_cast<CallExpr *>(unwrapped)) {
        if (c->ResolvedFn && c->ResolvedFn->Effect == EffectKind::Async)
          producesAsyncTask = true;
      } else if (auto *mc = dynamic_cast<MethodCallExpr *>(unwrapped)) {
        if (mc->ResolvedFn && mc->ResolvedFn->Effect == EffectKind::Async)
          producesAsyncTask = true;
      }
      bool isAwaitOrWait = dynamic_cast<AwaitExpr *>(unwrapped) != nullptr ||
                           dynamic_cast<WaitExpr *>(unwrapped) != nullptr;
      if (isAwaitOrWait) {
        if (initTy && isTaskLifetimeCarryingType(initTy)) {
          trackedVars.insert(Type::stripMorphology(varDecl->Name));
        }
      } else if (producesAsyncTask ||
                 (initTy && (isLifetimeCarryingType(initTy) || initTy->isReference() ||
                             initTy->isPointer()))) {
        trackedVars.insert(Type::stripMorphology(varDecl->Name));
      }
      return true;
    }
    return true;
  }

  if (auto *destruct = dynamic_cast<DestructuringDecl *>(node)) {
    if (destruct->Init && exprReferencesTracked(destruct->Init.get())) {
      Expr *unwrapped = unwrapExpr(destruct->Init.get());
      if (auto *v = dynamic_cast<VariableExpr *>(unwrapped)) {
        if (trackedVars.count(Type::stripMorphology(v->Name))) {
          for (const auto &var : destruct->Variables) {
            trackedVars.insert(Type::stripMorphology(var.Name));
          }
          return true;
        }
      }
      return checkSafeTaskConsumerBodyHelper(destruct->Init.get(), trackedVars, allowedSelfReceiver);
    }
    return true;
  }

  if (auto *guardBind = dynamic_cast<GuardBindStmt *>(node)) {
    if (guardBind->Target && exprReferencesTracked(guardBind->Target.get())) {
      Expr *unwrapped = unwrapExpr(guardBind->Target.get());
      if (auto *v = dynamic_cast<VariableExpr *>(unwrapped)) {
        if (trackedVars.count(Type::stripMorphology(v->Name))) {
          if (guardBind->Pat) {
            std::function<void(MatchArm::Pattern *)> collectPatternBindings =
                [&](MatchArm::Pattern *p) {
                  if (!p) return;
                  if (p->PatternKind == MatchArm::Pattern::Variable && !p->Name.empty()) {
                    trackedVars.insert(Type::stripMorphology(p->Name));
                  }
                  for (const auto &sp : p->SubPatterns) {
                    collectPatternBindings(sp.get());
                  }
                };
            collectPatternBindings(guardBind->Pat.get());
          }
        } else {
          return false;
        }
      } else {
        if (!checkSafeTaskConsumerBodyHelper(guardBind->Target.get(), trackedVars, allowedSelfReceiver))
          return false;
      }
    }
    if (guardBind->ElseBody && !checkSafeTaskConsumerBodyHelper(guardBind->ElseBody.get(), trackedVars, allowedSelfReceiver))
      return false;
    return true;
  }

  if (auto *del = dynamic_cast<DeleteStmt *>(node)) {
    if (del->Expression && exprReferencesTracked(del->Expression.get()))
      return false;
    return true;
  }

  if (auto *fr = dynamic_cast<FreeStmt *>(node)) {
    if ((fr->Expression && exprReferencesTracked(fr->Expression.get())) ||
        (fr->Count && exprReferencesTracked(fr->Count.get())))
      return false;
    return true;
  }

  if (auto *exprStmt = dynamic_cast<ExprStmt *>(node)) {
    return checkSafeTaskConsumerBodyHelper(exprStmt->Expression.get(), trackedVars, allowedSelfReceiver);
  }

  if (dynamic_cast<UnreachableStmt *>(node)) {
    return true;
  }

  // 2. Compound Expressions (control flow)
  if (auto *ifExpr = dynamic_cast<IfExpr *>(node)) {
    if (ifExpr->Condition && !checkSafeTaskConsumerBodyHelper(ifExpr->Condition.get(), trackedVars, allowedSelfReceiver))
      return false;
    if (ifExpr->Then && !checkSafeTaskConsumerBodyHelper(ifExpr->Then.get(), trackedVars, allowedSelfReceiver))
      return false;
    if (ifExpr->Else && !checkSafeTaskConsumerBodyHelper(ifExpr->Else.get(), trackedVars, allowedSelfReceiver))
      return false;
    return true;
  }

  if (auto *guardExpr = dynamic_cast<GuardExpr *>(node)) {
    if (guardExpr->Condition && !checkSafeTaskConsumerBodyHelper(guardExpr->Condition.get(), trackedVars, allowedSelfReceiver))
      return false;
    if (guardExpr->Then && !checkSafeTaskConsumerBodyHelper(guardExpr->Then.get(), trackedVars, allowedSelfReceiver))
      return false;
    if (guardExpr->Else && !checkSafeTaskConsumerBodyHelper(guardExpr->Else.get(), trackedVars, allowedSelfReceiver))
      return false;
    return true;
  }

  if (auto *loopExpr = dynamic_cast<LoopExpr *>(node)) {
    if (loopExpr->Condition && !checkSafeTaskConsumerBodyHelper(loopExpr->Condition.get(), trackedVars, allowedSelfReceiver))
      return false;
    if (loopExpr->Body && !checkSafeTaskConsumerBodyHelper(loopExpr->Body.get(), trackedVars, allowedSelfReceiver))
      return false;
    return true;
  }

  if (auto *forExpr = dynamic_cast<ForExpr *>(node)) {
    if (forExpr->Collection && exprReferencesTracked(forExpr->Collection.get()))
      return false;
    if (forExpr->Body && !checkSafeTaskConsumerBodyHelper(forExpr->Body.get(), trackedVars, allowedSelfReceiver))
      return false;
    if (forExpr->ElseBody && !checkSafeTaskConsumerBodyHelper(forExpr->ElseBody.get(), trackedVars, allowedSelfReceiver))
      return false;
    return true;
  }

  if (auto *matchExpr = dynamic_cast<MatchExpr *>(node)) {
    bool targetRef = matchExpr->Target && exprReferencesTracked(matchExpr->Target.get());
    bool isDirectVarTarget = false;

    if (targetRef) {
      Expr *unwrapped = unwrapExpr(matchExpr->Target.get());
      if (auto *v = dynamic_cast<VariableExpr *>(unwrapped)) {
        if (trackedVars.count(Type::stripMorphology(v->Name))) {
          isDirectVarTarget = true;
        }
      }
      if (!isDirectVarTarget) {
        if (!checkSafeTaskConsumerBodyHelper(matchExpr->Target.get(), trackedVars, allowedSelfReceiver))
          return false;
      }
    }

    for (const auto &arm : matchExpr->Arms) {
      if (arm->Guard && !checkSafeTaskConsumerBodyHelper(arm->Guard.get(), trackedVars, allowedSelfReceiver))
        return false;

      std::set<std::string> armTrackedVars = trackedVars;
      if (isDirectVarTarget && arm->Pat) {
        std::function<void(MatchArm::Pattern *)> collectPatternBindings =
            [&](MatchArm::Pattern *p) {
              if (!p) return;
              if (p->PatternKind == MatchArm::Pattern::Variable && !p->Name.empty()) {
                armTrackedVars.insert(Type::stripMorphology(p->Name));
              }
              for (const auto &sp : p->SubPatterns) {
                collectPatternBindings(sp.get());
              }
            };
        collectPatternBindings(arm->Pat.get());
      }

      if (arm->Body && !checkSafeTaskConsumerBodyHelper(arm->Body.get(), armTrackedVars, allowedSelfReceiver))
        return false;
    }
    return true;
  }

  if (auto *closure = dynamic_cast<ClosureExpr *>(node)) {
    if (closure->Body && !checkSafeTaskConsumerBodyHelper(closure->Body.get(), trackedVars, allowedSelfReceiver))
      return false;
    return true;
  }

  if (auto *unsafeExpr = dynamic_cast<UnsafeExpr *>(node)) {
    return checkSafeTaskConsumerBodyHelper(unsafeExpr->Expression.get(), trackedVars, allowedSelfReceiver);
  }

  // 3. Leaf/Direct Expressions
  if (auto *e = dynamic_cast<Expr *>(node)) {
    if (!exprReferencesTracked(e))
      return true;

    if (auto *bin = dynamic_cast<BinaryExpr *>(e)) {
      if (bin->Op == "=") {
        if (exprReferencesTracked(bin->LHS.get())) {
          return false;
        }

        if (exprReferencesTracked(bin->RHS.get())) {
          Expr *unwrappedRHS = unwrapExpr(bin->RHS.get());
          if (auto *v = dynamic_cast<VariableExpr *>(unwrappedRHS)) {
            if (trackedVars.count(Type::stripMorphology(v->Name))) {
              Expr *lhs = bin->LHS.get();
              while (auto *u = dynamic_cast<UnaryExpr *>(lhs)) lhs = u->RHS.get();
              if (auto *lv = dynamic_cast<VariableExpr *>(lhs)) {
                trackedVars.insert(Type::stripMorphology(lv->Name));
                return true;
              }
              if (!allowedSelfReceiver.empty()) {
                Expr *baseLhs = bin->LHS.get();
                while (baseLhs) {
                  if (auto *me = dynamic_cast<MemberExpr *>(baseLhs))
                    baseLhs = me->Object.get();
                  else if (auto *idx = dynamic_cast<ArrayIndexExpr *>(baseLhs))
                    baseLhs = idx->Array.get();
                  else if (auto *u = dynamic_cast<UnaryExpr *>(baseLhs))
                    baseLhs = u->RHS.get();
                  else if (auto *ce = dynamic_cast<CastExpr *>(baseLhs))
                    baseLhs = ce->Expression.get();
                  else
                    break;
                }
                if (auto *baseVar = dynamic_cast<VariableExpr *>(baseLhs)) {
                  if (Type::stripMorphology(baseVar->Name) == allowedSelfReceiver) {
                    return true;
                  }
                }
              }
              return false;
            }
            return false;
          }
          if (!checkSafeTaskConsumerBodyHelper(bin->RHS.get(), trackedVars, allowedSelfReceiver))
            return false;
          auto rhsTy = bin->RHS->ResolvedType;
          if (rhsTy && (isLifetimeCarryingType(rhsTy) || rhsTy->isReference() || rhsTy->isPointer())) {
            Expr *lhs = bin->LHS.get();
            while (auto *u = dynamic_cast<UnaryExpr *>(lhs)) lhs = u->RHS.get();
            if (auto *lv = dynamic_cast<VariableExpr *>(lhs)) {
              trackedVars.insert(Type::stripMorphology(lv->Name));
              return true;
            }
            return false;
          }
          return true;
        }
        return false;
      }
      return checkSafeTaskConsumerBodyHelper(bin->LHS.get(), trackedVars,
                                             allowedSelfReceiver) &&
             checkSafeTaskConsumerBodyHelper(bin->RHS.get(), trackedVars,
                                             allowedSelfReceiver);
    }

    if (dynamic_cast<StartExpr *>(e))
      return false;

    if (auto *mem = dynamic_cast<MemberExpr *>(e)) {
      if (mem->IsTaskStart || Type::stripMorphology(mem->Member) == "start")
        return false;
      return checkSafeTaskConsumerBodyHelper(mem->Object.get(), trackedVars, allowedSelfReceiver);
    }

    if (auto *mcall = dynamic_cast<MethodCallExpr *>(e)) {
      if (mcall->Method == "start" || Type::stripMorphology(mcall->Method) == "start")
        return false;
      if (exprReferencesTracked(mcall->Object.get())) {
        Expr *unwrappedObj = unwrapExpr(mcall->Object.get());
        if (!checkSafeTaskConsumerBodyHelper(unwrappedObj, trackedVars,
                                             allowedSelfReceiver))
          return false;
        bool objCarriesTracked =
            dynamic_cast<VariableExpr *>(unwrappedObj) != nullptr ||
            !unwrappedObj->ResolvedType ||
            unwrappedObj->ResolvedType->isUnknown() ||
            isLifetimeCarryingType(unwrappedObj->ResolvedType);
        if (objCarriesTracked) {
          if (!mcall->ResolvedFn ||
              (!isSafeSynchronousTaskConsumer(mcall->ResolvedFn, 0) &&
               !isSafeAsyncTaskConsumer(mcall->ResolvedFn, 0)))
            return false;
        }
      }
      for (size_t i = 0; i < mcall->Args.size(); ++i) {
        if (exprReferencesTracked(mcall->Args[i].get())) {
          Expr *unwrappedArg = unwrapExpr(mcall->Args[i].get());
          if (!checkSafeTaskConsumerBodyHelper(unwrappedArg, trackedVars,
                                               allowedSelfReceiver))
            return false;
          bool argCarriesTracked =
              dynamic_cast<VariableExpr *>(unwrappedArg) != nullptr ||
              !unwrappedArg->ResolvedType ||
              unwrappedArg->ResolvedType->isUnknown() ||
              isLifetimeCarryingType(unwrappedArg->ResolvedType);
          if (argCarriesTracked) {
            if (!mcall->ResolvedFn ||
                (!isSafeSynchronousTaskConsumer(mcall->ResolvedFn, i + 1) &&
                 !isSafeAsyncTaskConsumer(mcall->ResolvedFn, i + 1)))
              return false;
          }
        }
      }
      return true;
    }

    if (auto *call = dynamic_cast<CallExpr *>(e)) {
      if (call->Callee == "start" || Type::stripMorphology(call->Callee) == "start")
        return false;
      bool isBlockOn = (call->ResolvedFn && isTrustedStdTaskBlockOn(call->ResolvedFn));
      for (size_t i = 0; i < call->Args.size(); ++i) {
        if (exprReferencesTracked(call->Args[i].get())) {
          Expr *unwrappedArg = unwrapExpr(call->Args[i].get());
          if (isBlockOn) {
            if (!checkSafeTaskConsumerBodyHelper(unwrappedArg, trackedVars,
                                                 allowedSelfReceiver))
              return false;
            continue;
          }
          if (auto *v = dynamic_cast<VariableExpr *>(unwrappedArg)) {
            if (trackedVars.count(Type::stripMorphology(v->Name))) {
              if (!call->ResolvedFn ||
                  (!isSafeSynchronousTaskConsumer(call->ResolvedFn, i) &&
                   !isSafeAsyncTaskConsumer(call->ResolvedFn, i)))
                return false;
            } else {
              return false;
            }
          } else {
            // Nested non-variable sub-expression
            if (!checkSafeTaskConsumerBodyHelper(unwrappedArg, trackedVars, allowedSelfReceiver))
              return false;
            bool subProducesTask =
                (unwrappedArg->ResolvedType && isLifetimeCarryingType(unwrappedArg->ResolvedType));
            if (auto *subCall = dynamic_cast<CallExpr *>(unwrappedArg)) {
              if (subCall->ResolvedFn && subCall->ResolvedFn->Effect == EffectKind::Async)
                subProducesTask = true;
            } else if (auto *subMCall = dynamic_cast<MethodCallExpr *>(unwrappedArg)) {
              if (subMCall->ResolvedFn && subMCall->ResolvedFn->Effect == EffectKind::Async)
                subProducesTask = true;
            }
            if (subProducesTask) {
              if (!call->ResolvedFn ||
                  (!isSafeSynchronousTaskConsumer(call->ResolvedFn, i) &&
                   !isSafeAsyncTaskConsumer(call->ResolvedFn, i)))
                return false;
            }
          }
        }
      }
      return true;
    }

    if (auto *init = dynamic_cast<InitStructExpr *>(e)) {
      if (init->ResolvedType && isLifetimeCarryingType(init->ResolvedType))
        return false;
      for (const auto &member : init->Members) {
        if (exprReferencesTracked(member.second.get())) {
          Expr *unwrappedMem = unwrapExpr(member.second.get());
          if (dynamic_cast<VariableExpr *>(unwrappedMem) != nullptr)
            return false;
          if (unwrappedMem->ResolvedType && isLifetimeCarryingType(unwrappedMem->ResolvedType))
            return false;
          if (!checkSafeTaskConsumerBodyHelper(unwrappedMem, trackedVars, allowedSelfReceiver))
            return false;
        }
      }
      return true;
    }

    if (auto *unwrapProp = dynamic_cast<UnwrapPropagationExpr *>(e)) {
      if (unwrapProp->ResolvedType && isLifetimeCarryingType(unwrapProp->ResolvedType))
        return false;
      return checkSafeTaskConsumerBodyHelper(unwrapProp->Base.get(), trackedVars, allowedSelfReceiver);
    }

    if (auto * postfix = dynamic_cast<PostfixExpr *>(e)) {
      return checkSafeTaskConsumerBodyHelper(postfix->LHS.get(), trackedVars, allowedSelfReceiver);
    }

    if (auto *awaitE = dynamic_cast<AwaitExpr *>(e)) {
      return checkSafeTaskConsumerBodyHelper(awaitE->Expression.get(), trackedVars, allowedSelfReceiver);
    }

    if (auto *waitE = dynamic_cast<WaitExpr *>(e)) {
      return checkSafeTaskConsumerBodyHelper(waitE->Expression.get(), trackedVars, allowedSelfReceiver);
    }

    if (auto *cede = dynamic_cast<CedeExpr *>(e)) {
      return checkSafeTaskConsumerBodyHelper(cede->Value.get(), trackedVars, allowedSelfReceiver);
    }

    if (auto *pass = dynamic_cast<PassExpr *>(e)) {
      return checkSafeTaskConsumerBodyHelper(pass->Value.get(), trackedVars, allowedSelfReceiver);
    }

    if (auto *cast = dynamic_cast<CastExpr *>(e)) {
      return checkSafeTaskConsumerBodyHelper(cast->Expression.get(), trackedVars, allowedSelfReceiver);
    }

    if (auto *un = dynamic_cast<UnaryExpr *>(e)) {
      return checkSafeTaskConsumerBodyHelper(un->RHS.get(), trackedVars, allowedSelfReceiver);
    }

    if (auto *v = dynamic_cast<VariableExpr *>(e)) {
      return true;
    }

    return false;
  }

  // Fail-closed: any unhandled ASTNode is rejected as unsafe
  return false;
}

bool Sema::checkSafeTaskConsumerBody(ASTNode *body, const std::string &rootFormal, const std::string &allowedSelfReceiver) {
  if (!body) return true;
  std::set<std::string> trackedVars;
  trackedVars.insert(rootFormal);
  return checkSafeTaskConsumerBodyHelper(body, trackedVars, allowedSelfReceiver);
}

bool Sema::isSafeSynchronousTaskConsumer(FunctionDecl *calleeFn, size_t formalIndex) {
  if (!calleeFn || !calleeFn->Body) return false;
  if (calleeFn->Effect != EffectKind::None) return false;
  if (formalIndex >= calleeFn->Args.size()) return false;
  const auto &formalArg = calleeFn->Args[formalIndex];
  bool isDirectTaskFormal =
      formalArg.ResolvedType &&
      (taskResultType(formalArg.ResolvedType) != nullptr ||
       formalArg.ResolvedType->getSoulName().rfind("TaskHandle", 0) == 0);
  if (!formalArg.IsCeded && !isDirectTaskFormal) return false;

  std::shared_ptr<toka::Type> calleeRetTy = calleeFn->ResolvedReturnType;
  if (!calleeRetTy) {
    if (calleeFn->ReturnTypeSyntax)
      calleeRetTy = resolveType(toka::Type::fromSyntax(calleeFn->ReturnTypeSyntax));
    else if (!calleeFn->ReturnType.empty())
      calleeRetTy = resolveType(toka::Type::fromString(calleeFn->ReturnType));
  }

  const std::string formalName = Type::stripMorphology(calleeFn->Args[formalIndex].Name);
  bool routesToReturn = false;
  for (const auto &route : calleeFn->ReturnContract.Routes) {
    if (route.Target.Kind == ReturnDependencyTargetKind::ReturnValue) {
      for (const auto &src : route.Sources) {
        if (Type::stripMorphology(src.Root) == formalName) {
          routesToReturn = true;
          break;
        }
      }
    }
  }
  if (!routesToReturn) {
    for (const auto &dep : calleeFn->LifeDependencies) {
      if (Type::stripMorphology(extractPathRoot(dep)) == formalName) {
        routesToReturn = true;
        break;
      }
    }
  }

  if (calleeRetTy) {
    if (isTaskLifetimeCarryingType(calleeRetTy)) {
      return false;
    }
    if (isLifetimeCarryingType(calleeRetTy) ||
        calleeRetTy->isReference() ||
        calleeRetTy->isPointer()) {
      if (!isDirectTaskFormal || !routesToReturn)
        return false;
    }
  }

  if (isTrustedStdTaskBlockOn(calleeFn) && formalIndex == 0) {
    return true;
  }

  for (const auto &route : calleeFn->ReturnContract.Routes) {
    if (route.Target.Kind == ReturnDependencyTargetKind::ReceiverPoststate) {
      for (const auto &src : route.Sources) {
        if (Type::stripMorphology(src.Root) == formalName)
          return false;
      }
    }
  }

  static std::set<std::pair<FunctionDecl *, size_t>> activeChecking;
  auto key = std::make_pair(calleeFn, formalIndex);
  if (activeChecking.count(key))
    return false;
  activeChecking.insert(key);

  bool safe = checkSafeTaskConsumerBody(calleeFn->Body.get(), formalName);
  activeChecking.erase(key);
  return safe;
}

bool Sema::isSafeAsyncTaskConsumer(FunctionDecl *calleeFn, size_t formalIndex) {
  if (!calleeFn || !calleeFn->Body) return false;
  if (calleeFn->Effect != EffectKind::Async) return false;
  if (formalIndex >= calleeFn->Args.size()) return false;
  if (!calleeFn->Args[formalIndex].IsCeded) return false;

  std::shared_ptr<toka::Type> calleeRetTy = calleeFn->ResolvedReturnType;
  if (!calleeRetTy) {
    if (calleeFn->ReturnTypeSyntax)
      calleeRetTy = resolveType(toka::Type::fromSyntax(calleeFn->ReturnTypeSyntax));
    else if (!calleeFn->ReturnType.empty())
      calleeRetTy = resolveType(toka::Type::fromString(calleeFn->ReturnType));
  }
  auto resTy = taskResultType(calleeRetTy);
  if (resTy &&
      (isLifetimeCarryingType(resTy) || resTy->isReference() ||
       resTy->isPointer())) {
    return false;
  }

  const std::string formalName = Type::stripMorphology(calleeFn->Args[formalIndex].Name);
  for (const auto &route : calleeFn->ReturnContract.Routes) {
    if (route.Target.Kind == ReturnDependencyTargetKind::ReceiverPoststate) {
      for (const auto &src : route.Sources) {
        if (Type::stripMorphology(src.Root) == formalName)
          return false;
      }
    }
  }

  static std::set<std::pair<FunctionDecl *, size_t>> activeAsyncChecking;
  auto key = std::make_pair(calleeFn, formalIndex);
  if (activeAsyncChecking.count(key))
    return false;
  activeAsyncChecking.insert(key);

  bool safe = checkSafeTaskConsumerBody(calleeFn->Body.get(), formalName);
  activeAsyncChecking.erase(key);
  return safe;
}

bool Sema::checkSafeTaskForwarderBodyHelper(
    ASTNode *node,
    std::set<std::string> &trackedVars,
    size_t &returnPathsCount,
    bool &allReturnsTracked) {
  if (!node) return true;

  auto unwrapExpr = [](Expr *e) -> Expr * {
    while (e) {
      if (auto *c = dynamic_cast<CedeExpr *>(e)) { e = c->Value.get(); continue; }
      if (auto *p = dynamic_cast<PassExpr *>(e)) { e = p->Value.get(); continue; }
      if (auto *c = dynamic_cast<CastExpr *>(e)) { e = c->Expression.get(); continue; }
      if (auto *u = dynamic_cast<UnsafeExpr *>(e)) { e = u->Expression.get(); continue; }
      break;
    }
    return e;
  };

  std::function<bool(ASTNode *)> exprReferencesTracked = [&](ASTNode *n) -> bool {
    if (!n) return false;
    if (auto *v = dynamic_cast<VariableExpr *>(n)) {
      return trackedVars.count(Type::stripMorphology(v->Name)) > 0;
    }
    if (auto *m = dynamic_cast<MemberExpr *>(n)) {
      return exprReferencesTracked(m->Object.get());
    }
    if (auto *mc = dynamic_cast<MethodCallExpr *>(n)) {
      if (exprReferencesTracked(mc->Object.get())) return true;
      for (const auto &arg : mc->Args) {
        if (exprReferencesTracked(arg.get())) return true;
      }
      return false;
    }
    if (auto *call = dynamic_cast<CallExpr *>(n)) {
      for (const auto &arg : call->Args) {
        if (exprReferencesTracked(arg.get())) return true;
      }
      return false;
    }
    if (auto *u = dynamic_cast<UnaryExpr *>(n)) return exprReferencesTracked(u->RHS.get());
    if (auto *b = dynamic_cast<BinaryExpr *>(n)) {
      return exprReferencesTracked(b->LHS.get()) || exprReferencesTracked(b->RHS.get());
    }
    if (auto *c = dynamic_cast<CedeExpr *>(n)) return exprReferencesTracked(c->Value.get());
    if (auto *p = dynamic_cast<PassExpr *>(n)) return exprReferencesTracked(p->Value.get());
    if (auto *cast = dynamic_cast<CastExpr *>(n)) return exprReferencesTracked(cast->Expression.get());
    if (auto *uns = dynamic_cast<UnsafeExpr *>(n)) return exprReferencesTracked(uns->Expression.get());
    if (auto *ret = dynamic_cast<ReturnStmt *>(n)) return exprReferencesTracked(ret->ReturnValue.get());
    if (auto *ex = dynamic_cast<ExprStmt *>(n)) return exprReferencesTracked(ex->Expression.get());
    if (auto *vd = dynamic_cast<VariableDecl *>(n)) return exprReferencesTracked(vd->Init.get());
    return false;
  };

  if (auto *block = dynamic_cast<BlockStmt *>(node)) {
    for (const auto &stmt : block->Statements) {
      if (!checkSafeTaskForwarderBodyHelper(stmt.get(), trackedVars, returnPathsCount, allReturnsTracked))
        return false;
    }
    return true;
  }

  if (auto *unsafe = dynamic_cast<UnsafeStmt *>(node)) {
    return checkSafeTaskForwarderBodyHelper(unsafe->Statement.get(), trackedVars, returnPathsCount, allReturnsTracked);
  }

  if (auto *initBlock = dynamic_cast<InitBlockStmt *>(node)) {
    return checkSafeTaskForwarderBodyHelper(initBlock->Body.get(), trackedVars, returnPathsCount, allReturnsTracked);
  }

  auto isTrackedVarOrProjection = [&](Expr *expr) -> bool {
    Expr *curr = unwrapExpr(expr);
    while (auto *mem = dynamic_cast<MemberExpr *>(curr)) {
      if (mem->IsTaskStart || Type::stripMorphology(mem->Member) == "start")
        return false;
      curr = unwrapExpr(mem->Object.get());
    }
    if (auto *v = dynamic_cast<VariableExpr *>(curr)) {
      return trackedVars.count(Type::stripMorphology(v->Name)) > 0;
    }
    return false;
  };

  if (auto *ret = dynamic_cast<ReturnStmt *>(node)) {
    returnPathsCount++;
    if (!ret->ReturnValue) {
      allReturnsTracked = false;
      return false;
    }
    Expr *unwrapped = unwrapExpr(ret->ReturnValue.get());
    if (isTrackedVarOrProjection(unwrapped)) {
      return true;
    }
    if (auto *call = dynamic_cast<CallExpr *>(unwrapped)) {
      for (size_t i = 0; i < call->Args.size(); ++i) {
        Expr *argUnwrapped = unwrapExpr(call->Args[i].get());
        if (isTrackedVarOrProjection(argUnwrapped)) {
          if (call->ResolvedFn && isSafeSynchronousTaskForwarder(call->ResolvedFn, i)) {
            return true;
          }
        }
      }
    }
    if (auto *mcall = dynamic_cast<MethodCallExpr *>(unwrapped)) {
      if (isTrackedVarOrProjection(mcall->Object.get())) {
        if (mcall->ResolvedFn && isSafeSynchronousTaskForwarder(mcall->ResolvedFn, 0)) {
          return true;
        }
      }
      for (size_t i = 0; i < mcall->Args.size(); ++i) {
        if (isTrackedVarOrProjection(mcall->Args[i].get())) {
          if (mcall->ResolvedFn && isSafeSynchronousTaskForwarder(mcall->ResolvedFn, i + 1)) {
            return true;
          }
        }
      }
    }
    allReturnsTracked = false;
    return false;
  }

  if (auto *varDecl = dynamic_cast<VariableDecl *>(node)) {
    if (varDecl->Init && exprReferencesTracked(varDecl->Init.get())) {
      Expr *unwrapped = unwrapExpr(varDecl->Init.get());
      if (isTrackedVarOrProjection(unwrapped)) {
        trackedVars.insert(Type::stripMorphology(varDecl->Name));
        return true;
      }
      if (auto *call = dynamic_cast<CallExpr *>(unwrapped)) {
        for (size_t i = 0; i < call->Args.size(); ++i) {
          Expr *argUnwrapped = unwrapExpr(call->Args[i].get());
          if (isTrackedVarOrProjection(argUnwrapped)) {
            if (call->ResolvedFn && isSafeSynchronousTaskForwarder(call->ResolvedFn, i)) {
              trackedVars.insert(Type::stripMorphology(varDecl->Name));
              return true;
            }
          }
        }
      }
      if (auto *mcall = dynamic_cast<MethodCallExpr *>(unwrapped)) {
        if (isTrackedVarOrProjection(mcall->Object.get())) {
          if (mcall->ResolvedFn && isSafeSynchronousTaskForwarder(mcall->ResolvedFn, 0)) {
            trackedVars.insert(Type::stripMorphology(varDecl->Name));
            return true;
          }
        }
        for (size_t i = 0; i < mcall->Args.size(); ++i) {
          if (isTrackedVarOrProjection(mcall->Args[i].get())) {
            if (mcall->ResolvedFn && isSafeSynchronousTaskForwarder(mcall->ResolvedFn, i + 1)) {
              trackedVars.insert(Type::stripMorphology(varDecl->Name));
              return true;
            }
          }
        }
      }
      return false;
    }
    return true;
  }

  if (auto *exprStmt = dynamic_cast<ExprStmt *>(node)) {
    return checkSafeTaskForwarderBodyHelper(exprStmt->Expression.get(), trackedVars, returnPathsCount, allReturnsTracked);
  }

  if (dynamic_cast<UnreachableStmt *>(node)) {
    return true;
  }

  if (auto *ifExpr = dynamic_cast<IfExpr *>(node)) {
    if (ifExpr->Condition && exprReferencesTracked(ifExpr->Condition.get()))
      return false;
    if (ifExpr->Then && !checkSafeTaskForwarderBodyHelper(ifExpr->Then.get(), trackedVars, returnPathsCount, allReturnsTracked))
      return false;
    if (ifExpr->Else && !checkSafeTaskForwarderBodyHelper(ifExpr->Else.get(), trackedVars, returnPathsCount, allReturnsTracked))
      return false;
    return true;
  }

  if (auto *guardExpr = dynamic_cast<GuardExpr *>(node)) {
    if (guardExpr->Condition && exprReferencesTracked(guardExpr->Condition.get()))
      return false;
    if (guardExpr->Then && !checkSafeTaskForwarderBodyHelper(guardExpr->Then.get(), trackedVars, returnPathsCount, allReturnsTracked))
      return false;
    if (guardExpr->Else && !checkSafeTaskForwarderBodyHelper(guardExpr->Else.get(), trackedVars, returnPathsCount, allReturnsTracked))
      return false;
    return true;
  }

  if (auto *loopExpr = dynamic_cast<LoopExpr *>(node)) {
    if (loopExpr->Condition && exprReferencesTracked(loopExpr->Condition.get()))
      return false;
    if (loopExpr->Body && !checkSafeTaskForwarderBodyHelper(loopExpr->Body.get(), trackedVars, returnPathsCount, allReturnsTracked))
      return false;
    return true;
  }

  if (auto *matchExpr = dynamic_cast<MatchExpr *>(node)) {
    if (matchExpr->Target && exprReferencesTracked(matchExpr->Target.get()))
      return false;
    for (const auto &arm : matchExpr->Arms) {
      if (arm->Guard && exprReferencesTracked(arm->Guard.get()))
        return false;
      std::set<std::string> armTrackedVars = trackedVars;
      if (arm->Body && !checkSafeTaskForwarderBodyHelper(arm->Body.get(), armTrackedVars, returnPathsCount, allReturnsTracked))
        return false;
    }
    return true;
  }

  if (auto *e = dynamic_cast<Expr *>(node)) {
    if (!exprReferencesTracked(e))
      return true;

    if (dynamic_cast<MemberExpr *>(e) || dynamic_cast<MethodCallExpr *>(e))
      return false;

    if (auto *bin = dynamic_cast<BinaryExpr *>(e)) {
      if (bin->Op == "=") {
        if (exprReferencesTracked(bin->LHS.get())) return false;
        if (exprReferencesTracked(bin->RHS.get())) {
          Expr *unwrappedRHS = unwrapExpr(bin->RHS.get());
          if (isTrackedVarOrProjection(unwrappedRHS)) {
            Expr *lhs = bin->LHS.get();
            while (auto *u = dynamic_cast<UnaryExpr *>(lhs)) lhs = u->RHS.get();
            if (auto *lv = dynamic_cast<VariableExpr *>(lhs)) {
              trackedVars.insert(Type::stripMorphology(lv->Name));
              return true;
            }
          }
          return false;
        }
        return false;
      }
    }
    return false;
  }

  return false;
}

bool Sema::checkSafeTaskForwarderBody(ASTNode *body, const std::string &rootFormal) {
  if (!body) return false;
  std::set<std::string> trackedVars;
  trackedVars.insert(rootFormal);
  size_t returnPathsCount = 0;
  bool allReturnsTracked = true;
  bool ok = checkSafeTaskForwarderBodyHelper(body, trackedVars, returnPathsCount, allReturnsTracked);
  return ok && returnPathsCount > 0 && allReturnsTracked;
}

bool Sema::isSafeSynchronousTaskForwarder(FunctionDecl *calleeFn, size_t formalIndex) {
  if (!calleeFn || !calleeFn->Body) return false;
  if (calleeFn->Effect != EffectKind::None) return false;
  if (formalIndex >= calleeFn->Args.size()) return false;
  if (!calleeFn->Args[formalIndex].IsCeded) return false;

  std::shared_ptr<toka::Type> calleeRetTy = calleeFn->ResolvedReturnType;
  if (!calleeRetTy) {
    if (calleeFn->ReturnTypeSyntax)
      calleeRetTy = resolveType(toka::Type::fromSyntax(calleeFn->ReturnTypeSyntax));
    else if (!calleeFn->ReturnType.empty())
      calleeRetTy = resolveType(toka::Type::fromString(calleeFn->ReturnType));
  }
  if (!calleeRetTy || !isTaskLifetimeCarryingType(calleeRetTy)) {
    return false;
  }

  const std::string formalName = Type::stripMorphology(calleeFn->Args[formalIndex].Name);
  bool routes = false;
  for (const auto &route : calleeFn->ReturnContract.Routes) {
    if (route.Target.Kind == ReturnDependencyTargetKind::ReturnValue) {
      for (const auto &src : route.Sources) {
        if (Type::stripMorphology(src.Root) == formalName) {
          routes = true;
          break;
        }
      }
    }
  }
  if (!routes) {
    for (const auto &dep : calleeFn->LifeDependencies) {
      if (Type::stripMorphology(extractPathRoot(dep)) == formalName) {
        routes = true;
        break;
      }
    }
  }
  if (!routes) return false;

  static std::set<std::pair<FunctionDecl *, size_t>> activeChecking;
  auto key = std::make_pair(calleeFn, formalIndex);
  if (activeChecking.count(key))
    return false;
  activeChecking.insert(key);

  bool safe = checkSafeTaskForwarderBody(calleeFn->Body.get(), formalName);
  activeChecking.erase(key);
  return safe;
}

bool Sema::isSafeScopedActivationWrapper(FunctionDecl *calleeFn, size_t taskIndex, size_t scopeIndex) {
  if (!calleeFn || !calleeFn->Body) return false;
  if (calleeFn->Effect != EffectKind::None) return false;
  if (taskIndex >= calleeFn->Args.size() || scopeIndex >= calleeFn->Args.size()) return false;
  if (!calleeFn->Args[taskIndex].IsCeded) return false;

  const std::string taskFormal = Type::stripMorphology(calleeFn->Args[taskIndex].Name);
  const std::string scopeFormal = Type::stripMorphology(calleeFn->Args[scopeIndex].Name);

  auto *block = dynamic_cast<BlockStmt *>(calleeFn->Body.get());
  if (!block) return false;

  auto checkSpawnScopedCall = [&](CallExpr *call) -> bool {
    if (!call || !call->ResolvedFn) return false;
    if (!isTrustedStdAsyncActivationCall(call->ResolvedFn)) return false;
    if (call->Args.size() != 2) return false;
    auto *arg0 = dynamic_cast<VariableExpr *>(call->Args[0].get());
    Expr *arg1Val = call->Args[1].get();
    if (auto *c = dynamic_cast<CedeExpr *>(arg1Val)) arg1Val = c->Value.get();
    auto *arg1 = dynamic_cast<VariableExpr *>(arg1Val);
    if (!arg0 || !arg1) return false;
    if (Type::stripMorphology(arg0->Name) != scopeFormal ||
        Type::stripMorphology(arg1->Name) != taskFormal) return false;
    return true;
  };

  if (block->Statements.size() == 1) {
    if (auto *ret = dynamic_cast<ReturnStmt *>(block->Statements[0].get())) {
      Expr *retVal = ret->ReturnValue.get();
      while (retVal) {
        if (auto *c = dynamic_cast<CedeExpr *>(retVal)) { retVal = c->Value.get(); continue; }
        if (auto *cast = dynamic_cast<CastExpr *>(retVal)) { retVal = cast->Expression.get(); continue; }
        break;
      }
      auto *call = dynamic_cast<CallExpr *>(retVal);
      return checkSpawnScopedCall(call);
    }
    return false;
  }

  if (block->Statements.size() == 2) {
    auto *vd = dynamic_cast<VariableDecl *>(block->Statements[0].get());
    auto *ret = dynamic_cast<ReturnStmt *>(block->Statements[1].get());
    if (!vd || !ret) return false;

    Expr *initVal = vd->Init.get();
    while (initVal) {
      if (auto *c = dynamic_cast<CedeExpr *>(initVal)) { initVal = c->Value.get(); continue; }
      if (auto *cast = dynamic_cast<CastExpr *>(initVal)) { initVal = cast->Expression.get(); continue; }
      break;
    }
    auto *call = dynamic_cast<CallExpr *>(initVal);
    if (!checkSpawnScopedCall(call)) return false;

    Expr *retVal = ret->ReturnValue.get();
    while (retVal) {
      if (auto *c = dynamic_cast<CedeExpr *>(retVal)) { retVal = c->Value.get(); continue; }
      if (auto *cast = dynamic_cast<CastExpr *>(retVal)) { retVal = cast->Expression.get(); continue; }
      break;
    }
    auto *retVar = dynamic_cast<VariableExpr *>(retVal);
    if (!retVar) return false;
    return Type::stripMorphology(retVar->Name) == Type::stripMorphology(vd->Name);
  }

  return false;
}


bool Sema::isSafeMethodScopedActivationWrapper(
    FunctionDecl *calleeFn, size_t taskIndex, std::string &outScopeField) {
  outScopeField.clear();
  if (!calleeFn || !calleeFn->Body) return false;
  if (calleeFn->Effect != EffectKind::None) return false;
  if (calleeFn->Args.empty()) return false;
  if (taskIndex >= calleeFn->Args.size()) return false;
  if (!calleeFn->Args[taskIndex].IsCeded) return false;

  const std::string selfFormal = Type::stripMorphology(calleeFn->Args[0].Name);
  const std::string taskFormal = Type::stripMorphology(calleeFn->Args[taskIndex].Name);

  auto *block = dynamic_cast<BlockStmt *>(calleeFn->Body.get());
  if (!block) return false;

  auto checkSpawnScopedCall = [&](CallExpr *call) -> bool {
    if (!call || !call->ResolvedFn) return false;
    if (!isTrustedStdAsyncActivationCall(call->ResolvedFn)) return false;
    if (call->Args.size() != 2) return false;

    // Check scope argument (arg[0])
    Expr *arg0 = call->Args[0].get();
    while (arg0) {
      if (auto *c = dynamic_cast<CedeExpr *>(arg0)) { arg0 = c->Value.get(); continue; }
      if (auto *cast = dynamic_cast<CastExpr *>(arg0)) { arg0 = cast->Expression.get(); continue; }
      break;
    }
    if (!arg0) return false;

    if (auto *var = dynamic_cast<VariableExpr *>(arg0)) {
      if (Type::stripMorphology(var->Name) != selfFormal) return false;
      outScopeField = "";
    } else if (auto *mem = dynamic_cast<MemberExpr *>(arg0)) {
      auto *objVar = dynamic_cast<VariableExpr *>(mem->Object.get());
      if (!objVar || Type::stripMorphology(objVar->Name) != selfFormal) return false;
      std::string fieldName = Type::stripMorphology(mem->Member);
      outScopeField = fieldName;
    } else {
      return false;
    }

    // Check task argument (arg[1])
    Expr *arg1Val = call->Args[1].get();
    while (arg1Val) {
      if (auto *c = dynamic_cast<CedeExpr *>(arg1Val)) { arg1Val = c->Value.get(); continue; }
      if (auto *cast = dynamic_cast<CastExpr *>(arg1Val)) { arg1Val = cast->Expression.get(); continue; }
      break;
    }
    auto *arg1 = dynamic_cast<VariableExpr *>(arg1Val);
    if (!arg1 || Type::stripMorphology(arg1->Name) != taskFormal) return false;

    return true;
  };

  if (block->Statements.size() == 1) {
    if (auto *ret = dynamic_cast<ReturnStmt *>(block->Statements[0].get())) {
      Expr *retVal = ret->ReturnValue.get();
      while (retVal) {
        if (auto *c = dynamic_cast<CedeExpr *>(retVal)) { retVal = c->Value.get(); continue; }
        if (auto *cast = dynamic_cast<CastExpr *>(retVal)) { retVal = cast->Expression.get(); continue; }
        break;
      }
      auto *call = dynamic_cast<CallExpr *>(retVal);
      return checkSpawnScopedCall(call);
    }
    if (auto *exprStmt = dynamic_cast<ExprStmt *>(block->Statements[0].get())) {
      Expr *e = exprStmt->Expression.get();
      while (e) {
        if (auto *c = dynamic_cast<CedeExpr *>(e)) { e = c->Value.get(); continue; }
        if (auto *cast = dynamic_cast<CastExpr *>(e)) { e = cast->Expression.get(); continue; }
        break;
      }
      auto *call = dynamic_cast<CallExpr *>(e);
      return checkSpawnScopedCall(call);
    }
    return false;
  }

  if (block->Statements.size() == 2) {
    auto *vd = dynamic_cast<VariableDecl *>(block->Statements[0].get());
    auto *ret = dynamic_cast<ReturnStmt *>(block->Statements[1].get());
    if (!vd || !ret) return false;

    Expr *initVal = vd->Init.get();
    while (initVal) {
      if (auto *c = dynamic_cast<CedeExpr *>(initVal)) { initVal = c->Value.get(); continue; }
      if (auto *cast = dynamic_cast<CastExpr *>(initVal)) { initVal = cast->Expression.get(); continue; }
      break;
    }
    auto *call = dynamic_cast<CallExpr *>(initVal);
    if (!checkSpawnScopedCall(call)) return false;

    Expr *retVal = ret->ReturnValue.get();
    while (retVal) {
      if (auto *c = dynamic_cast<CedeExpr *>(retVal)) { retVal = c->Value.get(); continue; }
      if (auto *cast = dynamic_cast<CastExpr *>(retVal)) { retVal = cast->Expression.get(); continue; }
      break;
    }
    auto *retVar = dynamic_cast<VariableExpr *>(retVal);
    if (!retVar) return false;
    return Type::stripMorphology(retVar->Name) == Type::stripMorphology(vd->Name);
  }

  return false;
}

bool Sema::checkConsumingArgumentEscape(
    Expr *argument,
    const std::shared_ptr<toka::Type> &paramType,
    bool isCededParam,
    FunctionDecl *calleeFn,
    size_t formalIndex,
    const std::vector<std::unique_ptr<Expr>> &callArgs,
    ASTNode *callSite,
    Expr *methodReceiver) {
  if (!argument) return true;
  if (paramType && paramType->typeKind == Type::DynTrait && calleeFn &&
      formalIndex < calleeFn->Args.size() && getDependencyPathString(argument).empty()) {
    const auto &formal = calleeFn->Args[formalIndex];
    for (const auto &route : calleeFn->ReturnContract.Routes) {
      for (const auto &source : route.Sources) {
        if (source.Root == formal.Name) {
          error(argument, DiagID::ERR_BORROW_LIFETIME, calleeFn->Name, formal.Name);
          return false;
        }
      }
    }
  }
  bool isCallerCeded = dynamic_cast<CedeExpr *>(argument) != nullptr;
  Expr *exactValue = argument;
  if (auto *cede = dynamic_cast<CedeExpr *>(argument))
    exactValue = cede->Value.get();
  while (auto *cast = dynamic_cast<CastExpr *>(exactValue))
    exactValue = cast->Expression.get();

  auto valType = exactValue && exactValue->ResolvedType ? exactValue->ResolvedType : argument->ResolvedType;
  if (!valType)
    return true;

  bool isDirectTaskHandle =
      taskResultType(valType) != nullptr ||
      valType->getSoulName().rfind("TaskHandle", 0) == 0;
  if (!isCallerCeded && !isCededParam) {
    if (!isDirectTaskHandle)
      return true;
    if (calleeFn && isTrustedStdTaskModule(getDeclarationModuleScope(calleeFn)))
      return true;
  }

  bool checkBorrowLikeCarrier = false;
  if (isBorrowLikeType(valType) && calleeFn) {
    std::shared_ptr<toka::Type> calleeRetTy = calleeFn->ResolvedReturnType;
    if (!calleeRetTy) {
      if (calleeFn->ReturnTypeSyntax)
        calleeRetTy = resolveType(toka::Type::fromSyntax(calleeFn->ReturnTypeSyntax));
      else if (!calleeFn->ReturnType.empty())
        calleeRetTy = resolveType(toka::Type::fromString(calleeFn->ReturnType));
    }
    if (calleeFn->Effect == EffectKind::Async || !calleeFn->Body ||
        (calleeRetTy && isTaskLifetimeCarryingType(calleeRetTy))) {
      checkBorrowLikeCarrier = true;
    }
  }
  if (!isTaskLifetimeCarryingType(valType) && !checkBorrowLikeCarrier)
    return true;

  std::set<std::string> deps;
  bool hasUnknownSource = false;
  collectConsumingExpressionDependencies(exactValue, deps, hasUnknownSource,
                                         true);

  if (deps.empty()) {
    if (!m_LastBorrowSource.empty())
      deps.insert(m_LastBorrowSource);
    deps.insert(m_LastLifeDependencies.begin(), m_LastLifeDependencies.end());
  }
  if (deps.empty() && hasUnknownSource) {
    deps.insert("<unknown>");
  }

  std::set<std::string> expandedDeps = deps;
  for (const auto &d : deps) {
    if (d == "<unknown>") continue;
    SymbolInfo *dInfo = nullptr;
    std::string dAct;
    std::string dRoot = extractPathRoot(d);
    if (CurrentScope->findVariableWithDeref(dRoot, dInfo, dAct) && dInfo) {
      expandedDeps.insert(dInfo->LifeDependencySet.begin(), dInfo->LifeDependencySet.end());
      if (!dInfo->BorrowedFrom.empty())
        expandedDeps.insert(dInfo->BorrowedFrom);
    }
  }
  deps = std::move(expandedDeps);

  if (deps.empty())
    return true;

  for (const auto &depStr : deps) {
    if (depStr.empty()) continue;
    if (depStr == "<unknown>") {
      std::string targetName = calleeFn ? calleeFn->Name : (methodReceiver ? getPathString(methodReceiver) : getPathString(argument));
      error(callSite, DiagID::ERR_BORROW_LIFETIME, targetName, "unknown dependency");
      return false;
    }
    std::string root = extractPathRoot(depStr);
    SymbolInfo *depInfo = nullptr;
    std::string actualDepName = root;
    CurrentScope->findVariableWithDeref(root, depInfo, actualDepName);

    bool depIsParam = depInfo && depInfo->IsFunctionParameter;
    int depDepth = getScopeDepth(depStr);

    bool routesToReturn = false;
    if (calleeFn && formalIndex < calleeFn->Args.size()) {
      const std::string formalName =
          Type::stripMorphology(calleeFn->Args[formalIndex].Name);
      for (const auto &route : calleeFn->ReturnContract.Routes) {
        if (route.Target.Kind == ReturnDependencyTargetKind::ReturnValue) {
          for (const auto &src : route.Sources) {
            if (Type::stripMorphology(src.Root) == formalName)
              routesToReturn = true;
          }
        }
      }
      if (!routesToReturn) {
        for (const auto &dep : calleeFn->LifeDependencies) {
          if (Type::stripMorphology(extractPathRoot(dep)) == formalName) {
            routesToReturn = true;
            break;
          }
        }
      }
    }

    if (methodReceiver) {
      bool routesToReceiver = false;
      if (calleeFn && formalIndex < calleeFn->Args.size()) {
        const std::string formalName =
            Type::stripMorphology(calleeFn->Args[formalIndex].Name);
        for (const auto &route : calleeFn->ReturnContract.Routes) {
          if (route.Target.Kind == ReturnDependencyTargetKind::ReceiverPoststate) {
            for (const auto &src : route.Sources) {
              if (Type::stripMorphology(src.Root) == formalName)
                routesToReceiver = true;
            }
          }
        }
      }
      std::string receiverName = getPathString(methodReceiver);
      int receiverDepth = getScopeDepth(receiverName);
      SymbolInfo *recInfo = nullptr;
      std::string recRoot = extractPathRoot(receiverName);
      std::string actualRec = recRoot;
      CurrentScope->findVariableWithDeref(recRoot, recInfo, actualRec);
      bool recIsParam = recInfo && recInfo->IsFunctionParameter;

      if (routesToReceiver) {
        if (!calleeFn || !calleeFn->Body) {
          error(callSite, DiagID::ERR_BORROW_LIFETIME, receiverName, depStr);
          SourceLocation originLoc = findPathDeclaration(depStr);
          if (originLoc.isValid())
            DiagnosticEngine::report(originLoc, DiagID::NOTE_GENERIC,
                                     "shorter-lived dependency declared here");
          return false;
        }

        bool receiverHasScope = methodReceiver->ResolvedType && containsTaskScope(methodReceiver->ResolvedType);
        if (receiverHasScope) {
          std::string targetScopeField;
          bool isSafeMethodActivation =
              isSafeMethodScopedActivationWrapper(calleeFn, formalIndex, targetScopeField);
          if (!isSafeMethodActivation) {
            error(callSite, DiagID::ERR_BORROW_LIFETIME, receiverName, depStr);
            SourceLocation originLoc = findPathDeclaration(depStr);
            if (originLoc.isValid())
              DiagnosticEngine::report(originLoc, DiagID::NOTE_GENERIC,
                                       "shorter-lived dependency declared here");
            return false;
          }
          if ((recIsParam && !depIsParam) || receiverDepth < depDepth) {
            error(callSite, DiagID::ERR_BORROW_LIFETIME, receiverName, depStr);
            SourceLocation originLoc = findPathDeclaration(depStr);
            if (originLoc.isValid())
              DiagnosticEngine::report(originLoc, DiagID::NOTE_GENERIC,
                                       "shorter-lived dependency declared here");
            return false;
          }
          if (recInfo) {
            recInfo->LifeDependencySet.insert(depStr);
            recInfo->CarriesTaskDependency = true;
            if (!targetScopeField.empty()) {
              recInfo->FieldDependencySet[targetScopeField].insert(depStr);
            }
            if (depInfo) {
              recInfo->LifeDependencySet.insert(depInfo->LifeDependencySet.begin(),
                                                depInfo->LifeDependencySet.end());
              if (!targetScopeField.empty()) {
                recInfo->FieldDependencySet[targetScopeField].insert(
                    depInfo->LifeDependencySet.begin(),
                    depInfo->LifeDependencySet.end());
              }
              AccessPath depPath;
              depPath.RootID = depInfo->SymbolID;
              depPath.RootName = extractPathRoot(depStr);
              depPath.RootLoc = depInfo->DeclLoc;
              size_t retainingLevels = (CurrentScope->Depth >= receiverDepth)
                  ? static_cast<size_t>(CurrentScope->Depth - receiverDepth) : 0;
              if (auto conflict = PALCheckerState.accumulateCarrierBorrows(
                      recInfo->SymbolID, {depPath}, retainingLevels, receiverDepth, true, callSite->Loc)) {
                error(callSite, DiagID::ERR_BORROW_MUT, conflict->displayPath());
                return false;
              }
            }
          }
          if (routesToReturn) {
            m_LastLifeDependencies.insert(depStr);
          }
          continue;
        } else {
          std::string taskFormal = formalIndex < calleeFn->Args.size()
              ? Type::stripMorphology(calleeFn->Args[formalIndex].Name) : "";
          std::string selfFormal = calleeFn->Args.empty()
              ? "" : Type::stripMorphology(calleeFn->Args[0].Name);
          bool receiverCanHoldTask = methodReceiver->ResolvedType &&
              isTaskLifetimeCarryingType(methodReceiver->ResolvedType);
          std::string allowedSelf = receiverCanHoldTask ? selfFormal : "";

          if (taskFormal.empty() || !checkSafeTaskConsumerBody(calleeFn->Body.get(), taskFormal, allowedSelf)) {
            error(callSite, DiagID::ERR_BORROW_LIFETIME, receiverName, depStr);
            SourceLocation originLoc = findPathDeclaration(depStr);
            if (originLoc.isValid())
              DiagnosticEngine::report(originLoc, DiagID::NOTE_GENERIC,
                                       "shorter-lived dependency declared here");
            return false;
          }

          if ((recIsParam && !depIsParam) || receiverDepth < depDepth) {
            error(callSite, DiagID::ERR_BORROW_LIFETIME, receiverName, depStr);
            SourceLocation originLoc = findPathDeclaration(depStr);
            if (originLoc.isValid())
              DiagnosticEngine::report(originLoc, DiagID::NOTE_GENERIC,
                                       "shorter-lived dependency declared here");
            return false;
          }
          if (recInfo) {
            recInfo->FieldDependencySet.clear();
            recInfo->CarriesTaskDependency = true;
            recInfo->LifeDependencySet.insert(depStr);
            if (depInfo) {
              recInfo->LifeDependencySet.insert(depInfo->LifeDependencySet.begin(),
                                                depInfo->LifeDependencySet.end());
            }
            AccessPath depPath;
            depPath.RootID = depInfo->SymbolID;
            depPath.RootName = extractPathRoot(depStr);
            depPath.RootLoc = depInfo->DeclLoc;
            size_t retainingLevels = (CurrentScope->Depth >= receiverDepth)
                ? static_cast<size_t>(CurrentScope->Depth - receiverDepth) : 0;
            if (auto conflict = PALCheckerState.accumulateCarrierBorrows(
                    recInfo->SymbolID, {depPath}, retainingLevels, receiverDepth, true, callSite->Loc)) {
              error(callSite, DiagID::ERR_BORROW_MUT, conflict->displayPath());
              return false;
            }
          }
          if (routesToReturn) {
            m_LastLifeDependencies.insert(depStr);
          }
          continue;
        }
      }
    }

    bool isTrustedActivation = calleeFn && isTrustedStdAsyncActivationCall(calleeFn);
    bool hasTaskScopeSibling = false;
    size_t scopeSiblingArgIdx = 0;
    for (size_t siblingIdx = 0; siblingIdx < callArgs.size(); ++siblingIdx) {
      size_t actualFormalIdx = methodReceiver ? siblingIdx + 1 : siblingIdx;
      if (actualFormalIdx == formalIndex) continue;
      Expr *siblingExpr = callArgs[siblingIdx].get();
      if (!siblingExpr || !siblingExpr->ResolvedType) continue;
      if (isTaskScopeType(siblingExpr->ResolvedType)) {
        hasTaskScopeSibling = true;
        scopeSiblingArgIdx = siblingIdx;
        break;
      }
    }

    if (hasTaskScopeSibling) {
      size_t actualScopeFormalIdx = methodReceiver ? scopeSiblingArgIdx + 1 : scopeSiblingArgIdx;
      bool isAllowedActivation = isTrustedActivation ||
          (calleeFn && isSafeScopedActivationWrapper(calleeFn, formalIndex, actualScopeFormalIdx));
      if (isAllowedActivation) {
        Expr *siblingExpr = callArgs[scopeSiblingArgIdx].get();
        std::string sibName = getPathString(siblingExpr);
        int sibDepth = getScopeDepth(sibName);
        SymbolInfo *sibInfo = nullptr;
        std::string sibRoot = extractPathRoot(sibName);
        std::string actualSib = sibRoot;
        CurrentScope->findVariableWithDeref(sibRoot, sibInfo, actualSib);
        bool sibIsParam = sibInfo && sibInfo->IsFunctionParameter;
        if ((sibIsParam && !depIsParam) || sibDepth < depDepth) {
          error(callSite, DiagID::ERR_BORROW_LIFETIME, sibName, depStr);
          SourceLocation originLoc = findPathDeclaration(depStr);
          if (originLoc.isValid())
            DiagnosticEngine::report(originLoc, DiagID::NOTE_GENERIC,
                                     "shorter-lived dependency declared here");
          return false;
        }
        if (sibInfo) {
          sibInfo->LifeDependencySet.insert(depStr);
          sibInfo->CarriesTaskDependency = true;
          if (sibName.find('.') != std::string::npos) {
            std::string fieldName = sibName.substr(sibName.find('.') + 1);
            while (!fieldName.empty() && (fieldName.back() == '#' || fieldName.back() == '*' || fieldName.back() == '^'))
              fieldName.pop_back();
            sibInfo->FieldDependencySet[fieldName].insert(depStr);
          }
          if (depInfo) {
            sibInfo->LifeDependencySet.insert(depInfo->LifeDependencySet.begin(),
                                              depInfo->LifeDependencySet.end());
            AccessPath depPath;
            depPath.RootID = depInfo->SymbolID;
            depPath.RootName = extractPathRoot(depStr);
            depPath.RootLoc = depInfo->DeclLoc;
            size_t retainingLevels = (CurrentScope->Depth >= sibDepth)
                ? static_cast<size_t>(CurrentScope->Depth - sibDepth) : 0;
            if (auto conflict = PALCheckerState.accumulateCarrierBorrows(
                    sibInfo->SymbolID, {depPath}, retainingLevels, sibDepth, true, callSite->Loc)) {
              error(callSite, DiagID::ERR_BORROW_MUT, conflict->displayPath());
              return false;
            }
          }
        }
        if (routesToReturn) {
          m_LastLifeDependencies.insert(depStr);
        }
        continue;
      }
    } else {
      if (routesToReturn) {
        if (calleeFn && isSafeSynchronousTaskForwarder(calleeFn, formalIndex)) {
          m_LastLifeDependencies.insert(depStr);
          continue;
        }
      }
    }

    if (calleeFn && isSafeSynchronousTaskConsumer(calleeFn, formalIndex)) {
      // Safe synchronous consumption: the argument is consumed and dropped
      // within this synchronous call frame, while the caller's local source
      // dependency remains alive. It does not escape.
      continue;
    }

    if (calleeFn && calleeFn->Effect == EffectKind::Async && calleeFn->Body &&
        formalIndex < calleeFn->Args.size() &&
        calleeFn->Args[formalIndex].IsCeded) {
      const std::string formalName =
          Type::stripMorphology(calleeFn->Args[formalIndex].Name);
      std::shared_ptr<toka::Type> calleeRetTy = calleeFn->ResolvedReturnType;
      if (!calleeRetTy) {
        if (calleeFn->ReturnTypeSyntax)
          calleeRetTy = resolveType(toka::Type::fromSyntax(calleeFn->ReturnTypeSyntax));
        else if (!calleeFn->ReturnType.empty())
          calleeRetTy = resolveType(toka::Type::fromString(calleeFn->ReturnType));
      }
      auto resTy = taskResultType(calleeRetTy);
      bool resultCarriesBorrow =
          resTy && (isLifetimeCarryingType(resTy) || resTy->isReference() ||
                    resTy->isPointer());
      if ((!resultCarriesBorrow || routesToReturn) &&
          checkSafeTaskConsumerBody(calleeFn->Body.get(), formalName)) {
        m_LastLifeDependencies.insert(depStr);
        if (routesToReturn)
          m_LastTaskResultDependencies.insert(depStr);
        continue;
      }
    }

    if (!depIsParam) {
      std::string targetName = calleeFn ? calleeFn->Name : getPathString(argument);
      error(callSite, DiagID::ERR_BORROW_LIFETIME, targetName, depStr);
      SourceLocation originLoc = findPathDeclaration(depStr);
      if (originLoc.isValid())
        DiagnosticEngine::report(originLoc, DiagID::NOTE_GENERIC,
                                 "shorter-lived dependency declared here");
      return false;
    }
  }
  return true;
}

bool Sema::applyExternalCallEffects(
    FunctionDecl *function, const std::vector<Expr *> &actuals,
    const std::vector<std::optional<std::set<AccessPath>>> &checkedSources,
    Expr *call, const std::shared_ptr<Type> &resultType) {
  if (!function || actuals.size() != function->Args.size() ||
      checkedSources.size() != actuals.size()) {
    error(call, DiagID::ERR_SEMA_BINDING_TRANSFER_REJECTED,
          "ExternalCallFormalArityMismatch");
    return false;
  }
  auto formalIndex = [&](const std::string &name) -> size_t {
    for (size_t index = 0; index < function->Args.size(); ++index)
      if (function->Args[index].Name == name) return index;
    return function->Args.size();
  };
  bool receiverRoute = false;
  bool resultRoute = false;
  std::optional<std::set<AccessPath>> incoming = std::set<AccessPath>{};
  std::optional<std::set<AccessPath>> resultSources = std::set<AccessPath>{};
  for (const auto &route : function->ReturnContract.Routes) {
    if (route.Target.Kind == ReturnDependencyTargetKind::ReceiverPoststate) {
      receiverRoute = true;
      for (const auto &source : route.Sources) {
        if (source.Root == "self") continue; // Prior receiver sources survive.
        const size_t index = formalIndex(source.Root);
        if (index == actuals.size()) {
          error(call, DiagID::ERR_SEMA_BINDING_TRANSFER_REJECTED,
                "ReceiverEffectFormalUnavailable");
          return false;
        }
        if (!incoming || !checkedSources[index]) incoming.reset();
        else incoming->insert(checkedSources[index]->begin(),
                              checkedSources[index]->end());
      }
    } else if (route.Target.Kind == ReturnDependencyTargetKind::ReturnValue) {
      for (const auto &source : route.Sources) {
        if (source.Members.size() != 1 ||
            source.Members.front() != "external") continue;
        resultRoute = true;
        const size_t index = formalIndex(source.Root);
        if (index == actuals.size()) {
          error(call, DiagID::ERR_SEMA_BINDING_TRANSFER_REJECTED,
                "ResultExternalFormalUnavailable");
          return false;
        }
        if (!resultSources || !checkedSources[index]) resultSources.reset();
        else resultSources->insert(checkedSources[index]->begin(),
                                   checkedSources[index]->end());
      }
    }
  }
  SymbolInfo *receiver = nullptr;
  if (receiverRoute &&
      (function->Args.empty() || function->Args.front().Name != "self" ||
       !function->Args.front().IsValueMutable)) {
    error(call, DiagID::ERR_SEMA_BINDING_TRANSFER_REJECTED,
          "ReceiverEffectRequiresMutableSelf");
    return false;
  }
  if (receiverRoute && (actuals.empty() || !actuals[0])) {
    error(call, DiagID::ERR_SEMA_BINDING_TRANSFER_REJECTED,
          "ReceiverEffectActualUnavailable");
    return false;
  }
  if (receiverRoute && !safeBorrowFreeType(actuals[0]->ResolvedType)) {
    const auto path = canonicalizeAccessPath(makeAccessPath(actuals[0]));
    if (!path.RootID || !CurrentScope->findSymbolByID(path.RootID, receiver) ||
        !receiver) {
      error(call, DiagID::ERR_SEMA_BINDING_TRANSFER_REJECTED,
            "ReceiverEffectIdentityUnavailable");
      return false;
    }
  }
  if (safeBorrowFreeType(resultType))
    resultSources = std::set<AccessPath>{};
  if (receiver) {
    if (!receiver->ExternalValueDependencies || !incoming) {
      error(call, DiagID::ERR_SEMA_BINDING_TRANSFER_REJECTED,
            "ReceiverExternalSourcesUnknown");
      return false;
    }
    auto mergedSources = *receiver->ExternalValueDependencies;
    mergedSources.insert(incoming->begin(), incoming->end());
    if (!retainExternalValueBorrows(receiver, mergedSources, call))
      return false;
    receiver->ExternalValueTracked = true;
    receiver->ExternalValueDependencies = std::move(mergedSources);
  }
  if (resultRoute) {
    call->ExternalValueDependencies = std::move(resultSources);
    // An empty external set needs no new lifetime obligation. Leave the
    // ordinary return-source checker to classify static storage and internal
    // owned payloads; keep unknown and nonempty sources on this route.
    call->ExternalValueTracked = !call->ExternalValueDependencies ||
        !call->ExternalValueDependencies->empty();
  }
  return true;
}

bool Sema::isStaticReturnStorageCandidate(FunctionDecl *function) {
  if (!function || !function->Body || function->IsClosureInvoke ||
      function->Effect != EffectKind::None || !function->LifeDependencies.empty() ||
      !function->MemberDependencies.empty()) return false;
  auto type = function->ResolvedReturnType;
  return type && !type->isReference() && !type->isRawPointer() &&
         queryExplicitCedeStage0OwnershipReadOnly(type) == ValueOwnership::BorrowedView;
}

void Sema::prepareStaticReturnStorage(Expr *source) {
  if (!m_EnableStage1ExplicitCallerCede || m_IsPrecomputingCaptures) return;
  source = stage0SurfaceSource(source);
  if (auto *cast = dynamic_cast<CastExpr *>(source)) {
    prepareStaticReturnStorage(cast->Expression.get());
    return;
  }
  FunctionDecl *function = nullptr;
  if (auto *call = dynamic_cast<CallExpr *>(source)) {
    for (const auto &argument : call->Args) prepareStaticReturnStorage(argument.get());
    function = call->ResolvedFn;
  } else if (auto *method = dynamic_cast<MethodCallExpr *>(source)) {
    prepareStaticReturnStorage(method->Object.get());
    for (const auto &argument : method->Args) prepareStaticReturnStorage(argument.get());
    function = method->ResolvedFn;
  }
  // A forward declaration may not have its resolved result cached yet. The
  // normally checked call type selects preparation only; the definition's own
  // resolved type and all-return proof still decide whether facts are published.
  auto actual = source ? source->ResolvedType : nullptr;
  if (function && function->Body && !function->IsClosureInvoke &&
      function->Effect == EffectKind::None && function->LifeDependencies.empty() &&
      function->MemberDependencies.empty() && actual && !actual->isReference() &&
      !actual->isRawPointer() &&
      queryExplicitCedeStage0OwnershipReadOnly(actual) == ValueOwnership::BorrowedView)
    prepareCallableFactory(function);
}

static bool sameIndependentValueType(const std::shared_ptr<Type> &left,
                                     const std::shared_ptr<Type> &right) {
  if (!left || !right || !left->isUniquePtr() || !right->isUniquePtr() ||
      left->IsBlocked != right->IsBlocked) return false;
  auto a = left->getPointeeType(), b = right->getPointeeType();
  return a && b && a->withAttributes(false, a->IsNullable, a->IsBlocked)->equals(
      *b->withAttributes(false, b->IsNullable, b->IsBlocked));
}

void Sema::prepareResultIndependence(Expr *source) {
  source = stage0SurfaceSource(source);
  if (!source || !source->ResolvedType || !source->ResolvedType->isUniquePtr()) return;
  FunctionDecl *function = nullptr;
  if (auto *call = dynamic_cast<CallExpr *>(source)) function = call->ResolvedFn;
  if (auto *call = dynamic_cast<MethodCallExpr *>(source)) function = call->ResolvedFn;
  if (function && function->Body && !function->IsClosureInvoke)
    prepareCallableFactory(function);
}

std::shared_ptr<const ResultIndependenceFact> Sema::resultIndependence(Expr *source) {
  if (auto bytes = byteBufferFact(source)) {
    auto result = std::make_shared<ResultIndependenceFact>();
    result->Scope = CurrentFunction; result->ValueType = source->ResolvedType;
    result->RequiredArguments = bytes->RequiredArguments;
    result->Bytes = std::move(bytes);
    return result;
  }
  if (!source || !source->ResolvedType || !source->ResolvedType->isUniquePtr()) return {};
  if (auto task = taskResultFact(source); task && !task->TaskCarrier &&
      task->Origin == TaskResultFact::Kind::Independent) {
    auto proof = std::make_shared<ResultIndependenceFact>();
    proof->Scope = CurrentFunction; proof->ValueType = source->ResolvedType;
    proof->RequiredArguments = task->IndependentParameters;
    return proof;
  }
  const auto actual = source->ResolvedType;
  source = stage0SurfaceSource(source);
  if (!source) return {};
  if (auto *allocation = dynamic_cast<NewExpr *>(source)) {
    auto proof = allocation->ResultIndependence;
    return proof && proof->Scope == CurrentFunction &&
        sameIndependentValueType(proof->ValueType, actual) ? proof : nullptr;
  }
  auto *call = dynamic_cast<CallExpr *>(source);
  auto *method = dynamic_cast<MethodCallExpr *>(source);
  if (call || method) {
    FunctionDecl *function = call ? call->ResolvedFn : method->ResolvedFn;
    auto found = m_IndependentReturns.find(function);
    if (!function || !function->Body || function->IsClosureInvoke ||
        found == m_IndependentReturns.end() ||
        found->second->Scope != function ||
        m_CallableFactoryStates[function] != CallableFactoryState::Valid ||
        !sameIndependentValueType(found->second->ValueType, actual)) return {};
    if (function->TemplateOrigin) {
      auto entry = InstantiationCache.find(function->Name);
      if (entry == InstantiationCache.end() || !entry->second ||
          entry->second->Instance != function ||
          entry->second->Validation != GenericSpecializationValidationState::Valid) return {};
    }
    auto proof = std::make_shared<ResultIndependenceFact>();
    proof->ValueType = actual;
    proof->Scope = CurrentFunction;
    for (size_t index : found->second->RequiredArguments) {
      Expr *argument = call ? (index < call->Args.size() ? call->Args[index].get() : nullptr)
          : index == 0 ? method->Object.get()
          : index - 1 < method->Args.size() ? method->Args[index-1].get() : nullptr;
      auto actualProof = resultIndependence(argument);
      if (!actualProof) return {};
      proof->RequiredArguments.insert(actualProof->RequiredArguments.begin(), actualProof->RequiredArguments.end());
    }
    return proof;
  }
  auto path = makeAccessPath(source);
  if (!path.RootID || !path.Projections.empty()) return {};
  SymbolInfo *binding = nullptr;
  if (!CurrentScope->findSymbolByID(path.RootID, binding) || !binding || binding->IsPlaceAlias)
    return {};
  auto found = m_IndependentValues.find(path.RootID);
  if (found == m_IndependentValues.end() || found->second->Scope != CurrentFunction ||
      !sameIndependentValueType(found->second->ValueType, actual)) return {};
  return found->second;
}

bool Sema::prepareCallableReturnEnvironment(Expr *source) {
  source = stage0SurfaceSource(source);
  while (auto *cast = dynamic_cast<CastExpr *>(source)) {
    if (cast->Kind != CastKind::Ascription) break;
    source = stage0SurfaceSource(cast->Expression.get());
  }
  if (auto *call = dynamic_cast<CallExpr *>(source))
    return call->ResolvedType && (call->ResolvedType->isFunction() || call->ResolvedType->isDynFn()) &&
           call->ResolvedFn && prepareCallableFactory(call->ResolvedFn);
  if (auto *method = dynamic_cast<MethodCallExpr *>(source))
    return method->ResolvedType && (method->ResolvedType->isFunction() || method->ResolvedType->isDynFn()) &&
           method->ResolvedFn && prepareCallableFactory(method->ResolvedFn);
  return true; // Local/capture facts have their own existing validation path.
}

CallableEnvironmentFacts Sema::collectStage1CallableEnvironment(Expr *source) {
  source = stage0SurfaceSource(source);
  while (auto *ascription = dynamic_cast<CastExpr *>(source)) {
    if (ascription->Kind != CastKind::Ascription) break;
    source = stage0SurfaceSource(ascription->Expression.get());
  }
  auto *call = dynamic_cast<CallExpr *>(source);
  auto *method = dynamic_cast<MethodCallExpr *>(source);
  if (call || method) {
    auto *function = call ? call->ResolvedFn : method->ResolvedFn;
    const auto actualType = source->ResolvedType;
    if (!function || !function->ResolvedReturnType || !actualType ||
        (!actualType->isFunction() && !actualType->isDynFn()) ||
        actualType->isDynFn() != function->ResolvedReturnType->isDynFn() ||
        getCallableReceiverMode(*actualType) != getCallableReceiverMode(*function->ResolvedReturnType))
      return {};
    auto summary = m_ValidatedCallableReturnEnvironments.find(function);
    if (summary == m_ValidatedCallableReturnEnvironments.end() || !summary->second.Complete)
      return {}; // A return type or a bodyless declaration is not an environment proof.
    // A definition-local native owner is not a caller instance. Return/call
    // mapping for these witnesses is separate from ordinary dependency roots.
    if (!summary->second.NativeOwners.empty()) return {};
    if (function->TemplateOrigin) {
      auto cached = InstantiationCache.find(function->Name);
      if (cached == InstantiationCache.end() || !cached->second ||
          cached->second->Instance != function ||
          cached->second->Validation != GenericSpecializationValidationState::Valid)
        return {};
    }
    CallableEnvironmentFacts mapped;
    mapped.Complete = true;
    auto actualFor = [&](const AccessPath &origin) -> Expr * {
      for (size_t index = 0; index < function->Args.size(); ++index) {
        if (Type::stripMorphology(function->Args[index].Name) !=
            Type::stripMorphology(origin.RootName)) continue;
        if (method && index == 0) return method->Object.get();
        if (method && index - 1 < method->Args.size()) return method->Args[index - 1].get();
        if (call && index < call->Args.size()) return call->Args[index].get();
      }
      return nullptr;
    };
    for (const auto &origin : summary->second.Referents) {
      // Keep a conservative storage anchor. Source-less argument expressions
      // require a richer referent mapping and must not become independent.
      auto actual = canonicalizeAccessPath(makeAccessPath(actualFor(origin)));
      if (!actual || !actual.RootID || !actual.RootLoc.isValid()) return {};
      actual.Projections.insert(actual.Projections.end(), origin.Projections.begin(), origin.Projections.end());
      mapped.Referents.push_back(std::move(actual));
    }
    for (const auto &origin : summary->second.LocalBounds) {
      if (!origin.Projections.empty()) return {};
      auto actual = collectStage1CallableEnvironment(actualFor(origin));
      if (!actual.Complete) return {};
      mapped.Referents.insert(mapped.Referents.end(), actual.Referents.begin(), actual.Referents.end());
      mapped.LocalBounds.insert(mapped.LocalBounds.end(), actual.LocalBounds.begin(), actual.LocalBounds.end());
      mapped.NativeOwners.insert(mapped.NativeOwners.end(), actual.NativeOwners.begin(), actual.NativeOwners.end());
    }
    return mapped;
  }
  if (auto *binding = dynamic_cast<VariableExpr *>(source)) {
    SymbolInfo *info = nullptr;
    std::string name;
    if (CurrentScope->findVariableWithDeref(binding->Name, info, name) && info) {
      auto found = m_CallableEnvironments.find(info->SymbolID);
      if (found != m_CallableEnvironments.end()) {
        for (const auto &owner : found->second.NativeOwners)
          if (!nativeSyncOwnerLive(owner)) return {};
        return found->second;
      }
      if (info->IsFunctionParameter && CurrentFunction && info->TypeObj &&
          (info->TypeObj->isFunction() || info->TypeObj->isDynFn())) {
        const auto formal = std::find_if(CurrentFunction->Args.begin(), CurrentFunction->Args.end(),
            [&](const FunctionDecl::Arg &arg) {
              return Type::stripMorphology(arg.Name) == Type::stripMorphology(name);
            });
        if (formal != CurrentFunction->Args.end() && formal->ResolvedType &&
            formal->ResolvedType->typeKind == info->TypeObj->typeKind &&
            getCallableReceiverMode(*formal->ResolvedType) == getCallableReceiverMode(*info->TypeObj)) {
          auto origin = makeAccessPath(binding);
          if (origin.RootID == info->SymbolID && origin.RootLoc.isValid()) {
            CallableEnvironmentFacts bounded;
            bounded.Complete = true;
            bounded.LocalBounds.push_back(std::move(origin));
            return bounded;
          }
        }
      }
    }
    return {};
  }
  if (auto *member = dynamic_cast<MemberExpr *>(source);
      member && member->ResolvedType &&
      (member->ResolvedType->isFunction() || member->ResolvedType->isDynFn())) {
    auto object = resolveExplicitCedeStage0TypeReadOnly(member->Object->ResolvedType);
    if (object && (object->isPointer() || object->isSmartPointer() || object->isReference()))
      object = resolveExplicitCedeStage0TypeReadOnly(object->getPointeeType());
    auto shape = std::dynamic_pointer_cast<ShapeType>(object);
    if (!shape || !shape->Decl || member->Index < 0 ||
        static_cast<size_t>(member->Index) >= shape->Decl->Members.size()) return {};
    auto contract = resolveExplicitCedeStage0TypeReadOnly(
        getPhysicalType(shape->Decl->Members[member->Index]));
    if (!contract || !contract->withAttributes(member->ResolvedType->IsWritable,
            member->ResolvedType->IsNullable, member->ResolvedType->IsBlocked)
            ->equals(*member->ResolvedType)) return {};
    auto origin = canonicalizeAccessPath(makeAccessPath(member));
    if (!origin.RootID || !origin.RootLoc.isValid()) return {};
    CallableEnvironmentFacts bounded;
    bounded.Complete = true;
    bounded.LocalBounds.push_back(std::move(origin));
    return bounded;
  }
  auto *closure = dynamic_cast<ClosureExpr *>(source);
  if (!closure || !closure->HasBoundaryCaptureSummary ||
      closure->SynthesizedShapeName.empty()) return {};
  auto environment = ShapeMap.find(closure->SynthesizedShapeName);
  if (environment == ShapeMap.end() || !environment->second ||
      !environment->second->IsCompilerSynthesized) return {};

  // Prove independence from the checked physical capture layout, never Copy.
  std::set<const ShapeDecl *> visiting;
  std::function<bool(std::shared_ptr<Type>)> independent = [&](std::shared_ptr<Type> type) {
    type = resolveExplicitCedeStage0TypeReadOnly(type);
    if (!type || type->isUnknown() || type->isRawPointer() || type->isReference() ||
        type->isFunction() || type->isDynFn() || type->isAddrType() || type->isOAddrType())
      return false;
    if (type->isUniquePtr() || type->isSharedPtr()) return independent(type->getPointeeType());
    if (type->isArray()) return independent(type->getArrayElementType());
    if (!type->isShape()) return type->typeKind == Type::Primitive;
    auto shape = std::dynamic_pointer_cast<ShapeType>(type);
    if (!shape || !shape->Decl || !visiting.insert(shape->Decl).second) return false;
    const bool proven = std::all_of(shape->Decl->Members.begin(), shape->Decl->Members.end(),
        [&](const ShapeMember &member) { return independent(getPhysicalType(member)); });
    visiting.erase(shape->Decl);
    return proven;
  };

  CallableEnvironmentFacts result;
  for (const auto &member : environment->second->Members) {
    auto type = resolveExplicitCedeStage0TypeReadOnly(getPhysicalType(member));
    if (independent(type)) continue;
    const auto name = Type::stripMorphology(member.Name);
    const bool implicit = std::find(closure->ImplicitCaptures.begin(),
        closure->ImplicitCaptures.end(), name) != closure->ImplicitCaptures.end();
    auto capture = std::find_if(closure->ExplicitCaptures.begin(), closure->ExplicitCaptures.end(),
        [&](const CaptureItem &item) { return Type::stripMorphology(item.Name) == name; });
    if (!implicit && capture == closure->ExplicitCaptures.end()) return {};
    if (!implicit) {
      auto native = closure->NativeSyncCaptureRecipes.find(member.Name);
      if (native != closure->NativeSyncCaptureRecipes.end()) {
        auto witness = qualifyNativeSyncOwner(native->second, type);
        if (!witness) return {};
        if (witness->Channel) {
          auto captured = std::shared_ptr<NativeSyncOwnerWitness>(new NativeSyncOwnerWitness(*witness));
          captured->ChannelCapture = closure;
          captured->ChannelCaptureType = environment->second;
          captured->ChannelCaptureName = member.Name;
          witness = std::move(captured);
        } else if (witness->DataFile) {
          if (capture->Mode != CaptureMode::ExplicitCede) return {};
          auto captured = std::shared_ptr<NativeSyncOwnerWitness>(
              new NativeSyncOwnerWitness(*witness));
          captured->DataFileCapture = closure;
          captured->DataFileCaptureType = environment->second;
          captured->DataFileCaptureName = member.Name;
          witness = std::move(captured);
        }
        result.NativeOwners.push_back(std::move(witness));
        continue;
      }
    }
    auto value = std::make_unique<VariableExpr>(name);
    value->Loc = implicit ? closure->Loc : capture->Loc;
    std::vector<AccessPath> roots;
    std::vector<SourceLocation> storage;
    if (implicit) {
      AddressOfExpr reference(std::move(value));
      reference.Loc = closure->Loc;
      if (!collectActualReturnReferents(&reference, roots, &storage)) return {};
    } else {
      const auto ownership = queryExplicitCedeStage0OwnershipReadOnly(type);
      // Mixed/opaque payloads require a field-complete proof not available here.
      if (!type || (!type->isReference() && !type->isRawPointer() &&
          (!ownership || *ownership != ValueOwnership::BorrowedView))) return {};
      if (!collectActualReturnReferents(value.get(), roots, &storage)) return {};
    }
    if (roots.empty() && storage.empty()) return {};
    for (auto &root : roots) {
      if (!root || !root.RootID || !root.RootLoc.isValid()) return {};
      SymbolInfo *referent = nullptr;
      if (!CurrentScope->findSymbolByID(root.RootID, referent) || !referent) return {};
      auto referentType = resolveExplicitCedeStage0TypeReadOnly(referent->TypeObj);
      if (!referentType || referentType->isUnknown() || referentType->isRawPointer() ||
          referentType->isAddrType() || referentType->isOAddrType()) return {};
      if (std::find(result.Referents.begin(), result.Referents.end(), root) == result.Referents.end())
        result.Referents.push_back(std::move(root));
    }
  }
  result.Complete = true;
  return result;
}


Sema::Stage1BindingTransfer::Stage1BindingTransfer(
    Sema &owner, ASTNode *site, bool enabled) : Owner(owner), Site(site) {
  const bool uninstantiated = Owner.CurrentFunction &&
      !Owner.CurrentFunction->GenericParams.empty() &&
      !Owner.CurrentFunction->TemplateOrigin;
  if (enabled && Owner.m_EnableStage1ExplicitCallerCede &&
      !Owner.m_IsPrecomputingCaptures && !uninstantiated)
    Snapshot = Owner.captureStage0CallSnapshot();
}

const Sema::ActualReturnFieldOrigins *
Sema::Stage1BindingTransfer::capturePropagationOrigins(Expr *source) {
  if (!Snapshot || !dynamic_cast<UnwrapPropagationExpr *>(source)) return nullptr;
  const auto &diagnostics = DiagnosticEngine::records();
  if (std::any_of(diagnostics.begin() + std::min(Snapshot->DiagnosticStart, diagnostics.size()),
                  diagnostics.end(), [](const auto &record) { return record.Level == DiagLevel::Error; }))
    return nullptr;
  ActualReturnFieldOrigins origins;
  if (!Owner.collectActualBindingReferents(source, origins.Referents, &origins.StaticStorage) ||
      (origins.Referents.empty() && origins.StaticStorage.empty())) return nullptr;
  PropagatedOrigins = std::move(origins);
  PropagationSource = source;
  return &*PropagatedOrigins;
}

bool Sema::Stage1BindingTransfer::prepare(
    Expr *source, const std::shared_ptr<Type> &target,
    Expr *destination, bool validated, std::shared_ptr<Type> actual) {
  if (!Snapshot) return true;
  if (!validated) {
    if (auto *assignment = dynamic_cast<BinaryExpr *>(Site)) {
      assignment->BorrowedValueReplacementRequired = false;
      assignment->BorrowedValueReplacement.reset();
    }
  }
  const auto &diagnostics = DiagnosticEngine::records();
  auto hasNewError = [&] { return std::any_of(
          diagnostics.begin() + std::min(Snapshot->DiagnosticStart, diagnostics.size()),
          diagnostics.end(), [](const auto &record) { return record.Level == DiagLevel::Error; }); };
  if (validated && hasNewError()) return false;
  if (validated) {
    Owner.prepareStaticReturnStorage(source);
    Owner.prepareResultIndependence(source);
    if (hasNewError()) return false;
  }
  bool refreshCallable = false;
  bool refreshRawConstruction = false;
  // Channel-only concrete closure bridge. Do not activate the general
  // synthesized-shape environment path as part of this private contract.
  if (validated && actual && actual->isShape()) {
    auto shape = std::dynamic_pointer_cast<ShapeType>(actual);
    auto *closure = dynamic_cast<ClosureExpr *>(stage0SurfaceSource(source));
    const bool isClosureShape = shape && shape->Decl && shape->Decl->IsCompilerSynthesized &&
                                shape->Decl->Name.rfind("__Closure_", 0) == 0;
    if (isClosureShape) {
      auto environment = Owner.collectStage1CallableEnvironment(source);
      if (environment.Complete)
        CallableFacts = std::move(environment);
    }
  }
  if (validated) {
    Expr *candidate = source;
    while (candidate) {
      if (auto *unsafe = dynamic_cast<UnsafeExpr *>(candidate)) { candidate = unsafe->Expression.get(); continue; }
      if (auto *cede = dynamic_cast<CedeExpr *>(candidate)) { candidate = cede->Value.get(); continue; }
      auto *cast = dynamic_cast<CastExpr *>(candidate);
      if (!cast) break;
      if (cast->RawConstruction && cast->RawConstruction->SemaValidated) {
        refreshRawConstruction = Plan && Plan->Rejection == TransferPlanRejection::AccessCapabilityMismatch;
        break;
      }
      candidate = cast->Expression.get();
    }
  }
  if (validated && actual && (actual->isFunction() || actual->isDynFn())) {
    const bool consumingCopyMismatch = Plan &&
        Plan->Rejection == TransferPlanRejection::ContradictoryFacts &&
        Plan->Prepared.SourceView == TransferSourceView::CallableIdentity &&
        Plan->Prepared.Ownership == TransferOwnershipKind::OwnedCallable &&
        Plan->Prepared.CopyProof == TransferCopyProof::ProvenCopy;
    // Never retry an overlap, source-validity, permission or other rejection
    // merely because the environment is known. Only the diagnosed Copy tuple
    // mismatch and incomplete facts can be completed, through the full planner.
    if (Plan && !Plan->admitted() && !consumingCopyMismatch &&
        Plan->Rejection != TransferPlanRejection::IncompleteFacts) {
      Owner.error(source, DiagID::ERR_SEMA_BINDING_TRANSFER_REJECTED,
                  toString(Plan->Rejection));
      return false;
    }
    if (!Owner.prepareCallableReturnEnvironment(source)) {
      Owner.error(source, DiagID::ERR_SEMA_BINDING_TRANSFER_REJECTED,
                  "CallableReturnEnvironmentUnavailable");
      return false;
    }
    CallableFacts = Owner.collectStage1CallableEnvironment(source);
    if (!CallableFacts->Complete) {
      Owner.error(source, DiagID::ERR_SEMA_BINDING_TRANSFER_REJECTED,
                  toString(TransferPlanRejection::IncompleteFacts));
      return false;
    }
    auto scopeDepth = [&](uint64_t id) -> std::optional<int> {
      for (auto *scope = Owner.CurrentScope; scope; scope = scope->Parent)
        for (const auto &[_, symbol] : scope->Symbols)
          if (symbol.SymbolID == id) return scope->Depth;
      return std::nullopt;
    };
    auto destinationDepth = std::optional<int>(Owner.CurrentScope->Depth);
    if (destination) destinationDepth = scopeDepth(Owner.makeAccessPath(destination).RootID);
    auto withinLifetime = [&](const AccessPath &bound) {
      auto depth = scopeDepth(bound.RootID);
      return depth && destinationDepth && *destinationDepth >= *depth;
    };
    if (!std::all_of(CallableFacts->Referents.begin(), CallableFacts->Referents.end(), withinLifetime) ||
        !std::all_of(CallableFacts->LocalBounds.begin(), CallableFacts->LocalBounds.end(), withinLifetime)) {
      Owner.error(source, DiagID::ERR_SEMA_BINDING_TRANSFER_REJECTED,
                  toString(TransferPlanRejection::IncompleteFacts));
      return false;
    }
    Destination = destination;
    refreshCallable = !Plan || Plan->admitted() || consumingCopyMismatch;
  }
  if (validated && !Owner.checkConstructedRawFlow(source, target)) return false;
  if (!Plan || refreshCallable || refreshRawConstruction || (validated && Plan->admitted()) ||
      Plan->Rejection == TransferPlanRejection::IncompleteFacts ||
      (validated && !Plan->admitted() &&
       Plan->Prepared.SourceCategory == TransferSourceCategory::NoSourcePlace &&
       Plan->Prepared.SurfaceSpelling == TransferSurfaceSpelling::Bare)) {
    // H writes the destination binding, not the incoming pointee. Normal
    // assignment validation checks that write; retain all payload permissions.
    auto valueTarget = target;
    if (target && (target->isPointer() || target->isSmartPointer() || target->isReference() ||
                   target->isFunction() || target->isDynFn()))
      valueTarget = target->withAttributes(false, target->IsNullable, target->IsBlocked);
    Plan = Owner.recordExplicitCedeStage0NonCallPlan(
        Site, source, valueTarget,
        destination ? TransferDestination::Assignment : TransferDestination::Initialization,
        destination ? TransferEligibilityContext::Assignment : TransferEligibilityContext::Initialization,
        destination ? "assignment" : "initialization", destination, &*Snapshot,
        {}, {}, 0, !validated, validated, std::move(actual), validated,
        validated && PropagatedOrigins && PropagationSource == source ? &*PropagatedOrigins : nullptr);
  }
  if (validated && !Plan->admitted()) {
    const auto &diagnostics = DiagnosticEngine::records();
    const bool priorError = Snapshot && std::any_of(
        diagnostics.begin() + std::min(Snapshot->DiagnosticStart, diagnostics.size()),
        diagnostics.end(), [](const auto &record) { return record.Level == DiagLevel::Error; });
    if (Plan->Rejection == TransferPlanRejection::IncompleteFacts && priorError)
      return false;
    Owner.error(source, DiagID::ERR_SEMA_BINDING_TRANSFER_REJECTED,
                toString(Plan->Rejection));
    if (Plan->Rejection == TransferPlanRejection::AccessCapabilityMismatch) {
      const auto &facts = Plan->Prepared;
      auto capabilities = [](const auto &capability) {
        return std::string("H=") + (capability.HandleRebindable ? "1" : "0") +
               " P=" + (capability.PayloadWritable ? "1" : "0") +
               " complete=" + (capability.Complete ? "1" : "0");
      };
      DiagnosticEngine::report(source->Loc, DiagID::NOTE_GENERIC,
          "binding capability facts: actual " + facts.ActualTypeKey + " [" + capabilities(facts.ActualCapabilities) +
          "]; destination " + facts.FormalTypeKey + " [" + capabilities(facts.DestinationCapabilities) +
          "]; source flow [" + capabilities(facts.SourceFlowCeiling) +
          "]; destination flow [" + capabilities(facts.DestinationFlowCeiling) + "]");
    }
    return false;
  }
  if (validated && destination && Owner.m_JsonOwnedAdapters.count(Owner.CurrentFunction)) {
    const auto targetPath = Owner.makeAccessPath(destination);
    SymbolInfo *targetInfo = nullptr;
    if (targetPath.RootID && Owner.CurrentScope->findSymbolByID(targetPath.RootID, targetInfo) &&
        targetInfo && targetInfo->IsFunctionParameter && !targetInfo->IsCeded) {
      const auto &facts = Plan->Prepared;
      if (!facts.DependencyFactsComplete || !facts.DependencyRoots.empty() || facts.ReferentPlace ||
          !facts.StructuredReferentPlaces.empty()) {
        Owner.error(source, DiagID::ERR_SEMA_BINDING_TRANSFER_REJECTED,
                    "JsonReceiverRequiresIndependentValueUseFactoryInstead");
        return false;
      }
    }
  }
  if (validated && destination && target &&
      (target->isFunction() || target->isDynFn())) {
    const auto path = Owner.makeAccessPath(destination);
    SymbolInfo *binding = nullptr;
    if (!path.RootID || !path.Projections.empty() ||
        !Owner.CurrentScope->findSymbolByID(path.RootID, binding) || !binding ||
        binding->IsPlaceAlias || !binding->TypeObj ||
        (!binding->TypeObj->isFunction() && !binding->TypeObj->isDynFn()) ||
        (target->isDynFn() && binding->IsFunctionParameter && !binding->IsCeded)) {
      Owner.error(source, DiagID::ERR_SEMA_BINDING_TRANSFER_REJECTED,
                  toString(TransferPlanRejection::SourceTransferUnauthorized));
      return false;
    }
    if (target->isFunction() && Plan->Drop == TransferDropDisposition::NoLiability)
      AssignmentDisposition = CallableAssignmentDisposition::ThinValue;
    else if (target->isDynFn() && Plan->Source == TransferSourceDisposition::KeepLive &&
             Plan->ValueProduction == TransferValueProduction::CopyIdentity &&
             Plan->Prepared.CopyProof == TransferCopyProof::ProvenCopy &&
             Plan->Drop == TransferDropDisposition::SharedLiabilityIncremented)
      AssignmentDisposition = CallableAssignmentDisposition::RetainDynamic;
    else if (target->isDynFn() && Plan->Source != TransferSourceDisposition::KeepLive &&
             Plan->Source != TransferSourceDisposition::NoStateChange &&
             Plan->Drop == TransferDropDisposition::DestinationAssumesLiability)
      AssignmentDisposition = CallableAssignmentDisposition::TransferDynamic;
    else {
      Owner.error(source, DiagID::ERR_SEMA_BINDING_TRANSFER_REJECTED,
                  toString(TransferPlanRejection::IncompleteFacts));
      return false;
    }
  }
  if (validated && destination && target && target->isShape()) {
    auto *assignment = dynamic_cast<BinaryExpr *>(Site);
    const auto path = Owner.canonicalizeAccessPath(Owner.makeAccessPath(destination));
    SymbolInfo *binding = nullptr;
    if (assignment && !assignment->IsInitialization && !assignment->NativeSyncReplacementRequired &&
        dynamic_cast<VariableExpr *>(destination) && path.RootID && path.Projections.empty() &&
        Owner.CurrentScope->findSymbolByID(path.RootID, binding) && binding &&
        binding->IsFunctionParameter && !binding->IsCeded && !binding->IsPlaceAlias &&
        binding->TypeObj && binding->TypeObj->isShape() &&
        Plan->Prepared.DropLiabilityComplete && Plan->Prepared.CarriesDropLiability) {
      assignment->BorrowedValueReplacementRequired = true;
      auto exact = Snapshot->State.ExactPlaces.find(path.RootName);
      auto mask = Snapshot->State.InitMasks.find(path.RootName);
      if (!Plan->Prepared.DestinationFactsComplete || !Plan->Prepared.DestinationPlace ||
          Plan->Prepared.DestinationView != TransferSourceView::DirectValue ||
          !Plan->Prepared.DestinationCapabilities.Complete ||
          !Plan->Prepared.DestinationCapabilities.PayloadWritable ||
          exact == Snapshot->State.ExactPlaces.end() || !exact->second.isDefinitelyLive() ||
          mask == Snapshot->State.InitMasks.end() || mask->second != ~uint64_t(0)) {
        Owner.error(destination, DiagID::ERR_SEMA_BINDING_TRANSFER_REJECTED,
                    "BorrowedReplacementDestinationNotCompleteLive");
        return false;
      }
      auto replacement = std::make_shared<BorrowedValueReplacementPlan>();
      replacement->Destination = destination;
      replacement->Source = source;
      replacement->ValueType = target;
      replacement->Place = Plan->Prepared.DestinationPlace;
      replacement->SnapshotRevision = Snapshot->Revision;
      replacement->SemaValidated = true;
      BorrowedReplacement = std::move(replacement);
    }
  }
  if (validated && target && (target->isUniquePtr() || target->isSharedPtr())) {
    Expr *bindingSource = source;
    while (bindingSource) {
      bindingSource = stage0SurfaceSource(bindingSource);
      if (auto *cast = dynamic_cast<CastExpr *>(bindingSource);
          cast && (cast->Kind == CastKind::Implicit || cast->Kind == CastKind::Ascription)) {
        bindingSource = cast->Expression.get();
      } else if (auto *selector = dynamic_cast<UnaryExpr *>(bindingSource);
                 selector && selector->ResolvedType &&
                 ((selector->Op == TokenType::Caret && selector->ResolvedType->isUniquePtr()) ||
                  (selector->Op == TokenType::Tilde && selector->ResolvedType->isSharedPtr()))) {
        bindingSource = selector->RHS.get();
      } else break;
    }
    auto path = Owner.makeAccessPath(bindingSource);
    if (auto *variable = dynamic_cast<VariableExpr *>(bindingSource);
        variable && variable->ResolvedBindingID)
      path.RootID = variable->ResolvedBindingID;
    SymbolInfo *sourceBinding = nullptr;
    // Only a checked whole owner handoff carries this binding metadata.
    // Resolve the source by identity before defining a possibly shadowing
    // destination; neither its name nor its original initializer is replayed.
    if (path.RootID && path.Projections.empty() &&
        Owner.CurrentScope->findSymbolByID(path.RootID, sourceBinding) && sourceBinding &&
        sourceBinding->TypeObj &&
        ((target->isUniquePtr() && sourceBinding->TypeObj->isUniquePtr()) ||
         (target->isSharedPtr() && sourceBinding->TypeObj->isSharedPtr()))) {
      ManagedBorrows = ManagedBorrowDependencies{
          sourceBinding->LifeDependencySet, sourceBinding->FieldDependencySet};
      for (const auto &[field, roots] : ManagedBorrows->Fields)
        ManagedBorrows->Roots.insert(roots.begin(), roots.end());
      int targetDepth = Owner.CurrentScope->Depth;
      std::string targetName = "owner binding";
      if (destination) {
        const auto destinationPath = Owner.makeAccessPath(destination);
        bool found = false;
        for (auto *scope = Owner.CurrentScope; scope; scope = scope->Parent)
          for (const auto &[name, info] : scope->Symbols)
            if (destinationPath.RootID && destinationPath.Projections.empty() &&
                info.SymbolID == destinationPath.RootID) {
              targetDepth = scope->Depth;
              targetName = name;
              found = true;
            }
        if (!found) {
          Owner.error(destination, DiagID::ERR_SEMA_BINDING_TRANSFER_REJECTED, "IncompleteOwnerDestination");
          return false;
        }
      }
      for (const auto &dependency : ManagedBorrows->Roots) {
        auto referent = Owner.canonicalizeAccessPath(Owner.makeAccessPath(dependency));
        if (!referent.RootID || targetDepth < Owner.getScopeDepth(dependency)) {
          Owner.error(source, DiagID::ERR_BORROW_LIFETIME, targetName, dependency);
          return false;
        }
        // Retain the existing loan, including its exclusivity, for the new
        // binding's lifetime. Copying the owner does not acquire a new mutable
        // borrow or release any other owner's obligation.
        if (Owner.PALCheckerState.getState(referent) == PathState::Free &&
            !Owner.PALCheckerState.recordBorrow(referent, false, Site->Loc)) {
          Owner.error(source, DiagID::ERR_BORROW_MUT, dependency);
          return false;
        }
        Owner.PALCheckerState.commitTransient(referent,
            static_cast<size_t>(Owner.CurrentScope->Depth - targetDepth));
      }
      Destination = destination;
    } else if (Plan->Prepared.SourceCategory == TransferSourceCategory::NamedSourcePlace &&
               !Plan->Prepared.DependencyRoots.empty()) {
      // An unsupported projection/wrapper cannot erase a dependency which
      // the validated handoff already knows exists.
      Owner.error(source, DiagID::ERR_SEMA_BINDING_TRANSFER_REJECTED,
                  "OwnerDependencyHandoffUnavailable");
      return false;
    }
  }
  return true;
}

Sema::Stage1BindingTransfer::~Stage1BindingTransfer() {
  if (!Snapshot) return;
  const auto &diagnostics = DiagnosticEngine::records();
  const bool failed = !Completed || !Plan || !Plan->admitted() || std::any_of(
      diagnostics.begin() + std::min(Snapshot->DiagnosticStart, diagnostics.size()),
      diagnostics.end(), [](const auto &record) { return record.Level == DiagLevel::Error; });
  if (failed) {
    Owner.mergeAnalysisStates({Snapshot->State}, Snapshot->State.PAL);
    if (Site->Stage0Authority) Site->Stage0Authority->SemaValidated = false;
    if (auto *assignment = dynamic_cast<BinaryExpr *>(Site)) {
      assignment->CallableAssignment = CallableAssignmentDisposition::Unvalidated;
      assignment->BorrowedValueReplacement.reset();
    }
    return;
  }
  Stage0CodeGenAuthority authority;
  authority.Kind = Stage0CodeGenAuthorityKind::NonCallItem;
  authority.RequiresAuthority = requiresStage0CodeGenAuthority(*Plan);
  authority.SemaValidated = authority.Complete = authority.DestinationMatching = true;
  authority.SnapshotRevision = Snapshot->Revision;
  authority.Destination = Plan->Destination;
  authority.ItemPlan = *Plan;
  Site->Stage0Authority = std::move(authority);
  if (ManagedBorrows) {
    SymbolInfo *binding = nullptr;
    if (auto *variable = dynamic_cast<VariableDecl *>(Site))
      Owner.CurrentScope->findSymbolByID(variable->ResolvedBindingID, binding);
    else if (Destination)
      Owner.CurrentScope->findSymbolByID(Owner.makeAccessPath(Destination).RootID, binding);
    if (binding) {
      binding->LifeDependencySet = ManagedBorrows->Roots;
      binding->FieldDependencySet = ManagedBorrows->Fields;
    }
  }
  // Fresh bindings only. Mutation remains a conservative loss of evidence.
  if (auto *variable = dynamic_cast<VariableDecl *>(Site)) {
    SymbolInfo *binding = nullptr;
    std::string name;
    if (variable->Init && Owner.CurrentScope->findVariableWithDeref(variable->Name, binding, name) && binding) {
      // A type-closed new may already have an admitted pre-plan, so no
      // post-check replan was necessary. Seal its fact only at this successful
      // transaction commit, after normal initializer validation completed.
      if (auto *allocation = dynamic_cast<NewExpr *>(variable->Init.get());
          allocation && !allocation->ResultIndependence && allocation->ResolvedType &&
          allocation->ResolvedType->isUniquePtr() && Plan->Prepared.DependencyFactsComplete &&
          Plan->Prepared.Dependency == TransferDependencyKind::None &&
          Plan->Prepared.DependencyRoots.empty() && !Plan->Prepared.ReferentPlace) {
        auto proof = std::make_shared<ResultIndependenceFact>();
        proof->ValueType = allocation->ResolvedType;
        proof->Scope = Owner.CurrentFunction;
        bool complete = true;
        if (auto *init = dynamic_cast<InitStructExpr *>(allocation->Initializer.get()))
          for (const auto &field : init->Members)
            if (field.second->ResolvedType && field.second->ResolvedType->isUniquePtr()) {
              auto child = Owner.resultIndependence(field.second.get());
              if (!child) { complete = false; break; }
              proof->RequiredArguments.insert(child->RequiredArguments.begin(), child->RequiredArguments.end());
            }
        if (complete) allocation->ResultIndependence = std::move(proof);
      }
      auto proof = Owner.resultIndependence(variable->Init.get());
      if (proof) Owner.m_IndependentValues[binding->SymbolID] = std::move(proof);
      Owner.bindTaskResult(Owner.makeAccessPath(variable->Name), variable->Init.get());
      Owner.bindByteBuffer(Owner.makeAccessPath(variable->Name), variable->Init.get());
    }
  }
  if (auto *assignment = dynamic_cast<BinaryExpr *>(Site)) {
    Owner.bindTaskResult(Owner.makeAccessPath(assignment->LHS.get()), assignment->RHS.get());
    Owner.bindByteBuffer(Owner.makeAccessPath(assignment->LHS.get()), assignment->RHS.get());
    assignment->CallableAssignment = AssignmentDisposition;
    assignment->BorrowedValueReplacement = std::move(BorrowedReplacement);
  }
  if (CallableFacts && CallableFacts->Complete) {
    SymbolInfo *info = nullptr;
    std::string name;
    if (auto *variable = dynamic_cast<VariableDecl *>(Site))
      Owner.CurrentScope->findVariableWithDeref(variable->Name, info, name);
    else if (Destination) {
      auto path = Owner.makeAccessPath(Destination);
      if (path.RootID && path.Projections.empty())
        Owner.CurrentScope->findSymbolByID(path.RootID, info);
    }
    if (info) {
      Owner.m_CallableEnvironments[info->SymbolID] = *CallableFacts;
      // Preserve both actual referents and conservative contract bounds in
      // the existing lifetime collector; neither is a dependency-free claim.
      info->LifeDependencySet.clear();
      for (const auto &root : CallableFacts->Referents)
        info->LifeDependencySet.insert(root.toLegacyString());
      for (const auto &bound : CallableFacts->LocalBounds)
        info->LifeDependencySet.insert(bound.toLegacyString());
    }
  }
}

ExplicitCedePlan Sema::recordExplicitCedeStage0NonCallPlan(
    ASTNode *site, Expr *value, const std::shared_ptr<Type> &destinationType,
    TransferDestination destination, TransferEligibilityContext context,
    const std::string &boundary, Expr *destinationValue,
    const Stage0CallSnapshot *providedSnapshot,
    const std::string &groupIdentity, const std::string &edge,
    unsigned edgeIndex, bool deferBareIncompleteEvidence,
    bool normalSemaValidated, std::shared_ptr<Type> validatedActualType, bool publish,
    const ActualReturnFieldOrigins *propagatedOrigins) {
  const bool returnBehaviorPlan =
      destination == TransferDestination::Return &&
      m_EnableStage1ExplicitCallerCede;
  const bool standaloneBehaviorPlan =
      destination == TransferDestination::StatementEndDiscard &&
      m_EnableStage1ExplicitCallerCede;
  const bool bindingBehaviorPlan = m_EnableStage1ExplicitCallerCede &&
      (destination == TransferDestination::Initialization ||
       destination == TransferDestination::Assignment);
  const bool validatedAggregateEvidence = m_EnableStage1ExplicitCallerCede &&
      normalSemaValidated && !publish &&
      destination == TransferDestination::AggregateMember;
  if ((!SemanticEvidence::isNonCallTransferShadowEnabled() &&
       !returnBehaviorPlan && !standaloneBehaviorPlan && !bindingBehaviorPlan &&
       !validatedAggregateEvidence) ||
      m_IsPrecomputingCaptures || !site || !value)
    return {};

  std::vector<std::string> declaredReturnDependencies;
  if (destination == TransferDestination::Return && CurrentFunction) {
    declaredReturnDependencies = CurrentFunction->LifeDependencies;
    for (const auto &[_, dependencies] : CurrentFunction->MemberDependencies)
      declaredReturnDependencies.insert(declaredReturnDependencies.end(),
                                        dependencies.begin(),
                                        dependencies.end());
    std::sort(declaredReturnDependencies.begin(),
              declaredReturnDependencies.end());
    declaredReturnDependencies.erase(
        std::unique(declaredReturnDependencies.begin(),
                    declaredReturnDependencies.end()),
        declaredReturnDependencies.end());
  }

  std::optional<Stage0CallSnapshot> ownedSnapshot;
  if (!providedSnapshot) {
    ownedSnapshot = captureStage0CallSnapshot();
    providedSnapshot = &*ownedSnapshot;
  }
  auto actualType = queryExplicitCedeStage0NonCallType(value, destinationType);
  if (normalSemaValidated && hasQualifiedUnsafeRawConstruction(value) && value->ResolvedType &&
      value->ResolvedType->isRawPointer())
    actualType = value->ResolvedType;
  if (bindingBehaviorPlan && normalSemaValidated && validatedActualType &&
      !validatedActualType->isUnknown())
    actualType = std::move(validatedActualType);
  if (actualType && actualType->isNullType() && destinationType &&
      destinationType->isRawPointer() && destinationType->IsNullable)
    actualType = destinationType;
  if (bindingBehaviorPlan && normalSemaValidated &&
      dynamic_cast<NewExpr *>(stage0SurfaceSource(value)) && actualType &&
      destinationType && (actualType->isUniquePtr() || actualType->isSharedPtr()) &&
      (destinationType->isUniquePtr() || destinationType->isSharedPtr())) {
    auto actualPayload = resolveExplicitCedeStage0TypeReadOnly(actualType->getPointeeType());
    auto destinationPayload = resolveExplicitCedeStage0TypeReadOnly(destinationType->getPointeeType());
    if (actualPayload && destinationPayload &&
        (!destinationPayload->IsWritable || actualPayload->IsWritable) &&
        actualPayload->withAttributes(destinationPayload->IsWritable,
            actualPayload->IsNullable, actualPayload->IsBlocked)->equals(*destinationPayload))
      actualType = destinationType;
  }
  bool explicitCede = false;
  bool sawStandaloneCede = false;
  bool nestedStandaloneCede = false;
  bool structuredBorrowedTemporary = false;
  bool structuredCopyTemporary = false;
  std::vector<AccessPath> structuredBorrowedReferents;
  Expr *exactValue = value;
  while (exactValue) {
    if (auto *cede = dynamic_cast<CedeExpr *>(exactValue)) {
      if (standaloneBehaviorPlan && sawStandaloneCede) {
        nestedStandaloneCede = true;
        break;
      }
      sawStandaloneCede = true;
      // `cede callable(args)` consumes the callable receiver; the value
      // delivered to this non-call destination is still the call result, a
      // source-less temporary.  Do not reinterpret that receiver spelling as
      // `return cede <result>`.
      explicitCede = !isConsumingCallableInvocation(
          dynamic_cast<CallExpr *>(cede->Value.get()));
      exactValue = cede->Value.get();
    } else if (auto *unsafe = dynamic_cast<UnsafeExpr *>(exactValue)) {
      exactValue = unsafe->Expression.get();
    } else if (auto *postfix = dynamic_cast<PostfixExpr *>(exactValue);
               postfix && isShadowTransparentPostfix(postfix->Op)) {
      exactValue = postfix->LHS.get();
    } else if (auto *cast = dynamic_cast<CastExpr *>(exactValue)) {
      exactValue = cast->Expression.get();
    } else if (auto *pass = dynamic_cast<PassExpr *>(exactValue)) {
      exactValue = pass->Value.get();
    } else {
      break;
    }
  }
  auto bindingOrigins = [&](std::vector<AccessPath> &paths,
                            std::vector<SourceLocation> *statics,
                            std::map<std::string, ActualReturnFieldOrigins> *fields) {
    if (bindingBehaviorPlan && normalSemaValidated && propagatedOrigins &&
        dynamic_cast<UnwrapPropagationExpr *>(exactValue)) {
      paths = propagatedOrigins->Referents;
      if (statics) *statics = propagatedOrigins->StaticStorage;
      return true;
    }
    return collectActualBindingReferents(exactValue, paths, statics, fields);
  };
  if (auto *record = dynamic_cast<AnonymousRecordExpr *>(exactValue)) {
    bool fieldsComplete = !record->Fields.empty();
    bool hasBorrowedField = false;
    for (const auto &field : record->Fields) {
      Expr *fieldValue = field.second.get();
      while (fieldValue) {
        if (auto *cast = dynamic_cast<CastExpr *>(fieldValue))
          fieldValue = cast->Expression.get();
        else if (auto *unsafeExpr = dynamic_cast<UnsafeExpr *>(fieldValue))
          fieldValue = unsafeExpr->Expression.get();
        else
          break;
      }
      Expr *referent = nullptr;
      if (auto *address = dynamic_cast<AddressOfExpr *>(fieldValue))
        referent = address->Expression.get();
      else if (auto *unary = dynamic_cast<UnaryExpr *>(fieldValue);
               unary && unary->Op == TokenType::Ampersand)
        referent = unary->RHS.get();
      if (referent) {
        hasBorrowedField = true;
        AccessPath path = canonicalizeAccessPath(makeAccessPath(referent));
        if (!path)
          fieldsComplete = false;
        else {
          if (!path.RootLoc.isValid())
            path.RootLoc = findPathDeclaration(path.RootName);
          if (!path.RootLoc.isValid())
            fieldsComplete = false;
          else
            structuredBorrowedReferents.push_back(std::move(path));
        }
        continue;
      }
      auto fieldType = queryExplicitCedeStage0NonCallType(fieldValue, nullptr);
      auto fieldOwnership = queryExplicitCedeStage0OwnershipReadOnly(fieldType);
      if (fieldType && (fieldType->isReference() ||
          (fieldOwnership && *fieldOwnership == ValueOwnership::BorrowedView))) {
        hasBorrowedField = true;
        std::vector<AccessPath> origins;
        std::vector<SourceLocation> statics;
        if (!collectActualReturnReferents(fieldValue, origins, &statics) ||
            (origins.empty() && statics.empty()))
          fieldsComplete = false;
        else
          structuredBorrowedReferents.insert(structuredBorrowedReferents.end(),
                                             origins.begin(), origins.end());
        continue;
      }
      if (!fieldType || fieldType->isUnknown() ||
          queryExplicitCedeStage0CopyProof(fieldType) !=
              TransferCopyProof::ProvenCopy)
        fieldsComplete = false;
    }
    structuredBorrowedTemporary =
        fieldsComplete && !structuredBorrowedReferents.empty();
    structuredCopyTemporary =
        fieldsComplete && !hasBorrowedField;
  }
  const auto contextualDestination =
      destination == TransferDestination::Return && destinationType
          ? resolveExplicitCedeStage0TypeReadOnly(destinationType)
          : nullptr;
  const bool contextualReturnTemporary =
      dynamic_cast<NewExpr *>(exactValue) != nullptr ||
      dynamic_cast<CallExpr *>(exactValue) != nullptr ||
      dynamic_cast<MethodCallExpr *>(exactValue) != nullptr ||
      dynamic_cast<MatchExpr *>(exactValue) != nullptr ||
      dynamic_cast<InitStructExpr *>(exactValue) != nullptr ||
      dynamic_cast<ArrayExpr *>(exactValue) != nullptr ||
      dynamic_cast<RepeatedArrayExpr *>(exactValue) != nullptr ||
      dynamic_cast<ArrayInitExpr *>(exactValue) != nullptr ||
      dynamic_cast<ClosureExpr *>(exactValue) != nullptr ||
      dynamic_cast<AnonymousRecordExpr *>(exactValue) != nullptr ||
      (dynamic_cast<MemberExpr *>(exactValue) &&
       static_cast<MemberExpr *>(exactValue)->IsStatic);
  if ((!actualType || actualType->isUnknown()) && contextualDestination &&
      !contextualDestination->isUnknown() && contextualReturnTemporary) {
    // The return contract supplies the contextual result type.  This does not
    // bypass normal expression checking below: a mismatched overload or
    // callable result still diagnoses the call and suppresses CodeGen.
    actualType = contextualDestination;
  }
  auto legacy = buildShadowCallTransferPlan(
      site, exactValue ? exactValue : value, actualType, destinationType, false,
      false, false, false, false, CallTransferRoute::Ordinary, false,
      CallExecutionBoundary::None, 0, 0, true);
  if (nestedStandaloneCede) {
    // The inner destructive read produces a value; the outer cede has no
    // named source of its own. Do not flatten it back to the original place.
    legacy.ValueCategory = CallValueCategory::Temporary;
    legacy.SourcePlace = {};
    legacy.ReferentPath = {};
    legacy.DependencyPaths.clear();
  }
  if (structuredBorrowedTemporary) {
    legacy.ValueCategory = CallValueCategory::Temporary;
    legacy.SourcePlace = {};
    legacy.Dependency = CallDependencyDisposition::Borrowed;
    legacy.ReferentPath = structuredBorrowedReferents.front();
    legacy.DependencyPaths.clear();
    for (const auto &referent : structuredBorrowedReferents)
      legacy.DependencyPaths.push_back(referent.toLegacyString());
  }
  if (legacy.ValueCategory == CallValueCategory::Place &&
      (!legacy.SourcePlace || !legacy.SourcePlace.RootLoc.isValid())) {
    if (auto *variable = dynamic_cast<VariableExpr *>(exactValue)) {
      SymbolInfo *info = nullptr;
      Scope *scope = nullptr;
      std::string actualName;
      if (CurrentScope->findVariableWithDerefScope(
              variable->Name, info, actualName, scope) &&
          info) {
        AccessPath recovered;
        recovered.RootID = info->SymbolID;
        recovered.RootName = actualName;
        recovered.RootLoc = info->DeclLoc.isValid() ? info->DeclLoc
                                                    : variable->Loc;
        legacy.SourcePlace = canonicalizeAccessPath(recovered);
        if (info->IsPlaceAlias) {
          if (info->BorrowedPath)
            legacy.ReferentPath =
                canonicalizeAccessPath(info->BorrowedPath);
          else if (!info->BorrowedFrom.empty())
            legacy.ReferentPath = canonicalizeAccessPath(
                makeAccessPath(info->BorrowedFrom));
          if (legacy.ReferentPath) {
            legacy.Dependency = CallDependencyDisposition::Borrowed;
            legacy.DependencyPaths.assign(info->LifeDependencySet.begin(),
                                          info->LifeDependencySet.end());
            if (legacy.DependencyPaths.empty() &&
                !legacy.ReferentPath.RootName.empty())
              legacy.DependencyPaths.push_back(
                  legacy.ReferentPath.RootName);
          }
        }
      }
    }
  }
  if (legacy.ValueCategory == CallValueCategory::Place) {
    SymbolInfo *aliasInfo = nullptr;
    std::string aliasName;
    if (legacy.SourcePlace.RootID != 0)
      CurrentScope->findSymbolByID(legacy.SourcePlace.RootID, aliasInfo,
                                   &aliasName);
    if (!aliasInfo && !legacy.SourcePlace.RootName.empty())
      CurrentScope->findVariableWithDeref(legacy.SourcePlace.RootName,
                                          aliasInfo, aliasName);
    if (aliasInfo && aliasInfo->IsPlaceAlias &&
        (aliasInfo->BorrowedPath || !aliasInfo->BorrowedFrom.empty())) {
      AccessPath referent = aliasInfo->BorrowedPath
                                ? aliasInfo->BorrowedPath
                                : makeAccessPath(aliasInfo->BorrowedFrom);
      if (!referent.RootLoc.isValid() && !referent.RootName.empty()) {
        SymbolInfo *referentInfo = nullptr;
        std::string referentName;
        if (CurrentScope->findVariableWithDeref(
                referent.RootName, referentInfo, referentName) &&
            referentInfo) {
          referent.RootID = referentInfo->SymbolID;
          referent.RootLoc = referentInfo->DeclLoc;
          if (!referent.RootLoc.isValid() && referentInfo->ASTPtr)
            referent.RootLoc =
                static_cast<ASTNode *>(referentInfo->ASTPtr)->Loc;
        }
      }
      legacy.ReferentPath = canonicalizeAccessPath(referent);
      if (legacy.ReferentPath) {
        legacy.Dependency = CallDependencyDisposition::Borrowed;
        legacy.DependencyPaths.assign(aliasInfo->LifeDependencySet.begin(),
                                      aliasInfo->LifeDependencySet.end());
        if (legacy.DependencyPaths.empty())
          legacy.DependencyPaths.push_back(
              legacy.ReferentPath.toLegacyString());
      }
    }
  }
  if (auto *unary = dynamic_cast<UnaryExpr *>(exactValue);
      unary && (unary->Op == TokenType::Minus ||
                unary->Op == TokenType::Bang)) {
    legacy.ValueCategory = CallValueCategory::Temporary;
    legacy.SourcePlace = {};
  }
  if (auto *member = dynamic_cast<MemberExpr *>(exactValue);
      member && member->IsStatic && contextualReturnTemporary) {
    // Enum unit variants and associated constants have no runtime source
    // place to invalidate at the return boundary.
    legacy.ValueCategory = CallValueCategory::Temporary;
    legacy.SourcePlace = {};
  }
  if (legacy.ValueCategory == CallValueCategory::Temporary &&
      legacy.Dependency == CallDependencyDisposition::Indeterminate &&
      actualType && !actualType->isUnknown()) {
    auto payload = shadowCarrierPayload(actualType);
    std::string soul = payload ? Type::stripMorphology(payload->getSoulName())
                               : std::string{};
    if (payload && payload->isRawPointer())
      legacy.Dependency = CallDependencyDisposition::RawUnsafe;
    else if (payload &&
             (payload->isReference() || soul == "str" || soul == "bytes" ||
              soul == "cstr" || soul == "ViewStrSplitIterator" ||
              soul == "ViewStrLinesIterator"))
      legacy.Dependency = CallDependencyDisposition::Borrowed;
    else if (payload &&
             (payload->isShape() || payload->isSmartPointer() ||
              payload->isArray() || payload->isDynFn()))
      legacy.Dependency = CallDependencyDisposition::Unclassified;
    else if (payload)
      legacy.Dependency = CallDependencyDisposition::None;
  }
  // A declaration's dependency list is only a ceiling.  A resolved call with
  // one return dependency can identify its actual referent by substituting
  // the selected formal with the caller's corresponding argument.  Never
  // synthesize an actual path from the enclosing return declaration.
  if (returnBehaviorPlan && normalSemaValidated &&
      dynamic_cast<ViewStringExpr *>(exactValue) &&
      legacy.ValueCategory == CallValueCategory::Temporary &&
      legacy.Dependency == CallDependencyDisposition::Borrowed &&
      !legacy.SourcePlace && !legacy.ReferentPath &&
      legacy.DependencyPaths.empty()) {
    // This exact AST node denotes static literal storage, so it has no local
    // or parameter dependency.  Do not invent one from the declaration.
    legacy.Dependency = CallDependencyDisposition::None;
  }
  if ((destination == TransferDestination::Return ||
       (bindingBehaviorPlan && normalSemaValidated)) &&
      legacy.ValueCategory == CallValueCategory::Temporary) {
    if (auto *init = dynamic_cast<InitStructExpr *>(exactValue)) {
      auto shapeType = std::dynamic_pointer_cast<ShapeType>(actualType);
      ShapeDecl *shape = shapeType ? shapeType->Decl : nullptr;
      std::vector<AccessPath> actualPaths;
      bool complete = shape != nullptr;
      std::map<std::string, std::shared_ptr<Type>> substitutions;
      if (shape && shapeType &&
          shapeType->GenericArgs.size() == shape->GenericParams.size()) {
        for (size_t i = 0; i < shapeType->GenericArgs.size(); ++i)
          substitutions[shape->GenericParams[i].Name] = shapeType->GenericArgs[i];
      }
      if (shape) for (const auto &initializer : init->Members) {
        const auto &name = initializer.first;
        const auto &expression = initializer.second;
        auto field = std::find_if(shape->Members.begin(), shape->Members.end(),
            [&](const ShapeMember &member) {
              return Type::stripMorphology(member.Name) ==
                     Type::stripMorphology(name);
            });
        if (field == shape->Members.end()) { complete = false; continue; }
        auto fieldType = getPhysicalType(*field);
        if (fieldType && !substitutions.empty())
          fieldType = fieldType->substitute(substitutions);
        fieldType = resolveExplicitCedeStage0TypeReadOnly(fieldType);
        if (fieldType && fieldType->isRawPointer()) {
          if (bindingBehaviorPlan) complete = false;
          continue;
        }
        auto ownership = queryExplicitCedeStage0OwnershipReadOnly(fieldType);
        if (!ownership) { complete = false; continue; }
        if (*ownership != ValueOwnership::BorrowedView) continue;
        if (!collectActualReturnReferents(expression.get(), actualPaths)) complete = false;
      }
      if (complete && !actualPaths.empty()) {
        legacy.Dependency = CallDependencyDisposition::Borrowed;
        legacy.ReferentPath = actualPaths.front();
        legacy.DependencyPaths.clear();
        for (const auto &path : actualPaths)
          legacy.DependencyPaths.push_back(path.toLegacyString());
      }
    }
  }
  if ((destination == TransferDestination::Return ||
       (bindingBehaviorPlan && normalSemaValidated)) &&
      legacy.ValueCategory == CallValueCategory::Temporary &&
      (legacy.Dependency == CallDependencyDisposition::Borrowed ||
       legacy.Dependency == CallDependencyDisposition::Unclassified)) {
    std::vector<AccessPath> actualPaths;
    std::map<std::string, ActualReturnFieldOrigins> actualFields;
    auto *address = dynamic_cast<UnaryExpr *>(exactValue);
    const bool referenceConstruction =
        dynamic_cast<AddressOfExpr *>(exactValue) ||
        (address && address->Op == TokenType::Ampersand) ||
        isMemberReferenceConstruction(exactValue);
    if ((dynamic_cast<CallExpr *>(exactValue) ||
         dynamic_cast<MethodCallExpr *>(exactValue) ||
         dynamic_cast<MatchExpr *>(exactValue) ||
         dynamic_cast<WaitExpr *>(exactValue) || dynamic_cast<AwaitExpr *>(exactValue) || referenceConstruction ||
         (dynamic_cast<MemberExpr *>(exactValue) && actualType && actualType->isReference()) ||
         dynamic_cast<ArrayExpr *>(exactValue) ||
         dynamic_cast<RepeatedArrayExpr *>(exactValue) ||
         (bindingBehaviorPlan && (dynamic_cast<InitStructExpr *>(exactValue) ||
                                 dynamic_cast<UnwrapPropagationExpr *>(exactValue)))) &&
        (bindingBehaviorPlan
             ? bindingOrigins(actualPaths, nullptr, &actualFields)
             : collectActualReturnReferents(exactValue, actualPaths)) &&
        !actualPaths.empty()) {
      legacy.Dependency = CallDependencyDisposition::Borrowed;
      legacy.ReferentPath = actualPaths.front();
      legacy.DependencyPaths.clear();
      for (const auto &path : actualPaths)
        legacy.DependencyPaths.push_back(path.toLegacyString());
    }
  }
  legacy.ExplicitCede = explicitCede;
  const bool validatedCallableBinding = bindingBehaviorPlan && normalSemaValidated &&
      actualType && (actualType->isFunction() || actualType->isDynFn());
  std::optional<CallableEnvironmentFacts> callableEnvironment;
  const bool checkedStandaloneCallable = standaloneBehaviorPlan && actualType &&
      (actualType->isFunction() || actualType->isDynFn()) &&
      legacy.ValueCategory == CallValueCategory::Place;
  if (validatedCallableBinding || checkedStandaloneCallable) {
    callableEnvironment = collectStage1CallableEnvironment(exactValue);
    legacy.ReferentPath = {};
    legacy.DependencyPaths.clear();
    if (!callableEnvironment->Complete) {
      legacy.Dependency = CallDependencyDisposition::Indeterminate;
    } else if (callableEnvironment->Referents.empty() && callableEnvironment->LocalBounds.empty()) {
      legacy.Dependency = CallDependencyDisposition::None;
    } else {
      legacy.Dependency = CallDependencyDisposition::Unclassified;
      if (!callableEnvironment->Referents.empty())
        legacy.ReferentPath = callableEnvironment->Referents.front();
      for (const auto &root : callableEnvironment->Referents)
        legacy.DependencyPaths.push_back(root.toLegacyString());
      for (const auto &bound : callableEnvironment->LocalBounds)
        legacy.DependencyPaths.push_back(bound.toLegacyString());
    }
  }
  auto facts = buildExplicitCedeStage0ActualFacts(
      exactValue ? exactValue : value, actualType, legacy,
      &providedSnapshot->State, providedSnapshot->Revision, true,
      destination == TransferDestination::Return || (bindingBehaviorPlan && normalSemaValidated));
  if (normalSemaValidated) {
    auto task = taskResultFact(exactValue);
    auto bytes = byteBufferFact(exactValue);
    if (bytes || (task && !task->TaskCarrier && task->Origin == TaskResultFact::Kind::Independent)) {
      facts.Dependency = TransferDependencyKind::None;
      facts.DependencyFactsComplete = true;
      facts.ReferentPlace.reset();
      facts.DependencyRoots.clear();
      facts.StructuredReferentPlaces.clear();
      if (facts.SourceCategory == TransferSourceCategory::NoSourcePlace &&
          (facts.Ownership == TransferOwnershipKind::OwnedValue ||
           facts.Ownership == TransferOwnershipKind::UniqueOwner ||
           facts.Ownership == TransferOwnershipKind::SharedOwner ||
           (facts.Ownership == TransferOwnershipKind::PlainValue && facts.CopyProof == TransferCopyProof::ProvenNonCopy)))
        facts.TemporaryEligibility = TransferTemporaryEligibility::Eligible;
    }
  }
  if (bindingBehaviorPlan && normalSemaValidated && actualType && actualType->isInteger() &&
      facts.SourceCategory == TransferSourceCategory::NoSourcePlace &&
      queryExplicitCedeStage0OwnershipReadOnly(actualType) == ValueOwnership::Trivial &&
      facts.CopyProof == TransferCopyProof::ProvenCopy && !facts.CarriesDropLiability) {
    if (auto *unary = dynamic_cast<UnaryExpr *>(exactValue); unary && unary->Op == TokenType::Tilde) {
      facts.SourceView = TransferSourceView::DirectValue;
      facts.Ownership = TransferOwnershipKind::PlainValue;
      facts.TemporaryEligibility = TransferTemporaryEligibility::Ineligible;
    }
  }
  if (normalSemaValidated && actualType && actualType->isRawPointer()) {
    Expr *surface = value;
    while (surface) {
      if (auto *unsafe = dynamic_cast<UnsafeExpr *>(surface)) { surface = unsafe->Expression.get(); continue; }
      if (auto *cede = dynamic_cast<CedeExpr *>(surface)) { surface = cede->Value.get(); continue; }
      auto *cast = dynamic_cast<CastExpr *>(surface);
      if (!cast) break;
      if (cast->Kind == CastKind::Conversion && cast->Expression->ResolvedType &&
          !cast->Expression->ResolvedType->isAddrType() &&
          (cast->Expression->ResolvedType->isInteger() ||
           cast->Expression->ResolvedType->isFloatingPoint() ||
           cast->Expression->ResolvedType->isBoolean()) &&
          cast->ResolvedType && cast->ResolvedType->isRawPointer()) {
        // Deny pointee authority from scalar binding mutability. This is not
        // an Addr construction and can never consume its granting plan.
        facts.ActualCapabilities.Complete = true;
        facts.ActualCapabilities.PayloadWritable = false;
        facts.ActualCapabilities.HandleRebindable = false;
        facts.RawWriteAuthority.clear();
        break;
      }
      if (cast->Kind == CastKind::Conversion && cast->Expression->ResolvedType &&
          cast->Expression->ResolvedType->isAddrType() && cast->ResolvedType && cast->ResolvedType->isRawPointer()) {
        // Addr's own value mutability is not pointee authority. Only this
        // explicit, Sema-qualified construction introduces a new raw P.
        const auto &plan = cast->RawConstruction;
        const bool admitted = plan && plan->SemaValidated && plan->RestrictionsComplete &&
            plan->Authority == RawWriteAuthority::UnsafeCallerPrecondition;
        facts.ActualCapabilities.Complete = true;
        facts.ActualCapabilities.PayloadWritable = admitted;
        facts.ActualCapabilities.HandleRebindable = false;
        if (admitted) facts.RawWriteAuthority = "UnsafeCallerPrecondition";
        break;
      }
      surface = cast->Expression.get();
    }
  }
  if ((standaloneBehaviorPlan || validatedCallableBinding) && actualType &&
      (actualType->isFunction() || actualType->isDynFn()) &&
      facts.SourceView == TransferSourceView::CallableIdentity &&
      (facts.SourceCategory == TransferSourceCategory::NamedSourcePlace ||
       (validatedCallableBinding && callableEnvironment->Complete &&
        facts.SourceCategory == TransferSourceCategory::NoSourcePlace))) {
    // The callable's receiver contract survives discarding its binding. A
    // consuming value is not Copy merely because it has a function carrier.
    const bool consuming =
        getCallableReceiverMode(*actualType) == CallableReceiverMode::Consuming;
    facts.Ownership = consuming ? TransferOwnershipKind::OwnedCallable
                               : TransferOwnershipKind::CallableIdentity;
    facts.CopyProof = consuming ? TransferCopyProof::ProvenNonCopy
                               : TransferCopyProof::ProvenCopy;
    // A dyn carrier releases its environment owner at statement end, even
    // for a non-consuming callable. Thin fn values have no such owner.
    facts.CarriesDropLiability = actualType->isDynFn();
    facts.DropLiabilityComplete = true;
    if (facts.CarriesDropLiability) facts.LiabilityIdentityComplete = false;
    if (facts.CarriesDropLiability && facts.SourcePlace) {
      facts.LiabilityIdentity = facts.SourcePlace->root().canonicalKey();
      facts.LiabilityIdentityComplete = true;
    }
    if (validatedCallableBinding && facts.SourceCategory == TransferSourceCategory::NoSourcePlace)
      facts.TemporaryEligibility = consuming && facts.DependencyFactsComplete &&
              facts.Dependency == TransferDependencyKind::None && !facts.ReferentPlace &&
              facts.DependencyRoots.empty()
          ? TransferTemporaryEligibility::Eligible : TransferTemporaryEligibility::Ineligible;
  }
  if ((returnBehaviorPlan || (bindingBehaviorPlan && normalSemaValidated && !validatedCallableBinding)) &&
      (normalSemaValidated || facts.SourceCategory == TransferSourceCategory::NamedSourcePlace)) {
    std::vector<AccessPath> dynamicOrigins;
    std::vector<SourceLocation> staticOrigins;
    std::map<std::string, ActualReturnFieldOrigins> fieldOrigins;
    const bool originsComplete = bindingBehaviorPlan
        ? bindingOrigins(dynamicOrigins, &staticOrigins, &fieldOrigins)
        : collectActualReturnReferents(exactValue, dynamicOrigins, &staticOrigins);
    if (bindingBehaviorPlan && normalSemaValidated && !originsComplete &&
        facts.Dependency == TransferDependencyKind::Structural)
      facts.DependencyFactsComplete = false;
    if (originsComplete &&
        !facts.CarriesDropLiability &&
        (facts.Ownership == TransferOwnershipKind::BorrowedView ||
         facts.Ownership == TransferOwnershipKind::PlainValue)) {
      auto originKey = [&](SourceLocation location) {
        auto *module = getLexicalModule(location);
        std::string origin = module && !module->ShadowLogicalModulePath.empty()
            ? "crate:" + module->ShadowCrateId + ";module:" + module->ShadowLogicalModulePath
            : stage0FallbackModuleOrigin(location);
        return origin.empty() ? std::string("crate:external;module:source") : origin;
      };
      auto staticIdentity = [&](SourceLocation location) {
        const auto source = DiagnosticEngine::SrcMgr->getFullSourceLoc(location);
        return SemanticIdentityBuilder::semanticNode(originKey(location),
            "static-literal:" + std::to_string(source.Line) + ":" + std::to_string(source.Column));
      };
      for (const auto &location : staticOrigins) {
        auto identity = staticIdentity(location);
        if (identity) facts.StaticStorageOrigins.push_back(identity.value());
      }
      if (!staticOrigins.empty() && facts.StaticStorageOrigins.size() == staticOrigins.size()) {
        if (dynamicOrigins.empty()) {
          facts.Dependency = TransferDependencyKind::None;
          facts.DependencyFactsComplete = true;
          facts.DependencyRoots.clear();
          facts.ReferentPlace.reset();
        }
        // Static borrowed storage does not make an owning temporary eligible.
        facts.TemporaryEligibility = TransferTemporaryEligibility::Ineligible;
      }
      if (bindingBehaviorPlan && normalSemaValidated &&
          (facts.Dependency == TransferDependencyKind::Structural ||
           facts.Dependency == TransferDependencyKind::Borrowed ||
           !facts.StaticStorageOrigins.empty())) {
        for (const auto &[field, origins] : fieldOrigins) {
          for (const auto &path : origins.Referents) {
            auto identity = stage0PlaceIdentity(path, originKey(path.RootLoc));
            if (identity) facts.ResultFieldReferents[field].push_back(*identity);
            else facts.DependencyFactsComplete = false;
          }
          for (const auto &location : origins.StaticStorage) {
            auto identity = staticIdentity(location);
            if (identity) facts.ResultFieldStaticStorage[field].push_back(identity.value());
            else facts.DependencyFactsComplete = false;
          }
        }
      }
    }
    if (legacy.SourcePlace.RootID &&
        m_ReturnSourceUnknownRoots.count(legacy.SourcePlace.RootID) &&
        (facts.Dependency == TransferDependencyKind::Borrowed ||
         facts.Dependency == TransferDependencyKind::Structural))
      facts.DependencyFactsComplete = false;
  }
  if (structuredCopyTemporary && returnBehaviorPlan && normalSemaValidated) {
    // Normal Sema has already validated every field and the contextual return
    // type.  A source-less anonymous record whose fields are all proven Copy
    // is itself a Copy temporary; no source place or Drop liability is
    // transferred.
    facts.SourceCategory = TransferSourceCategory::NoSourcePlace;
    facts.SourcePlace.reset();
    facts.SourceView = TransferSourceView::DirectValue;
    facts.Ownership = TransferOwnershipKind::PlainValue;
    facts.CopyProof = TransferCopyProof::ProvenCopy;
    facts.Dependency = TransferDependencyKind::None;
    facts.ReferentPlace.reset();
    facts.DependencyRoots.clear();
    facts.DependencyFactsComplete = true;
    facts.TemporaryEligibility = TransferTemporaryEligibility::Ineligible;
    facts.CarriesDropLiability = false;
    facts.DropLiabilityComplete = true;
    facts.LiabilityIdentity.clear();
    facts.LiabilityIdentityComplete = true;
  }
  if (structuredBorrowedTemporary) {
    for (const auto &referent : structuredBorrowedReferents) {
      std::string origin;
      if (ModuleScope *module = getLexicalModule(referent.RootLoc);
          module && !module->ShadowCrateId.empty() &&
          !module->ShadowLogicalModulePath.empty())
        origin = "crate:" + module->ShadowCrateId +
                 ";module:" + module->ShadowLogicalModulePath;
      if (origin.empty())
        origin = stage0FallbackModuleOrigin(referent.RootLoc);
      if (origin.empty())
        origin = "crate:external;module:source";
      if (auto identity = stage0PlaceIdentity(referent, origin))
        facts.StructuredReferentPlaces.push_back(*identity);
    }
    if (returnBehaviorPlan && normalSemaValidated) {
      facts.SourceView = TransferSourceView::DirectValue;
      facts.Ownership = TransferOwnershipKind::PlainValue;
      facts.CopyProof = TransferCopyProof::ProvenNonCopy;
      facts.TemporaryEligibility = TransferTemporaryEligibility::Ineligible;
      facts.CarriesDropLiability = false;
      facts.DropLiabilityComplete = true;
      facts.LiabilityIdentity.clear();
      facts.LiabilityIdentityComplete = true;
    } else if (returnBehaviorPlan) {
      // Reference fields are Copy identities individually, but the record's
      // escape authority depends on exact per-field referents and the return
      // contract.  Keep the preflight non-authoritative until normal Sema has
      // validated that dependency mapping.
      facts.CopyProof = TransferCopyProof::Indeterminate;
      facts.DependencyFactsComplete = false;
    }
  }
  if (auto *arr = dynamic_cast<ArrayExpr *>(exactValue)) {
    if (destination == TransferDestination::AggregateMember) {
      facts.DependencyFactsComplete = false;
      facts.Eligibility = TransferEligibility::Ineligible;
      facts.TemporaryEligibility = TransferTemporaryEligibility::Ineligible;
    } else {
    auto targetElem = actualType && actualType->isArray()
        ? actualType->getArrayElementType()
        : (destinationType && destinationType->isArray()
               ? destinationType->getArrayElementType()
               : nullptr);
    targetElem = resolveExplicitCedeStage0TypeReadOnly(targetElem);
    ExplicitCedeNonCallGroupFacts groupFacts;
    groupFacts.Destination = TransferDestination::AggregateMember;
    groupFacts.ExpectedSnapshotRevision = providedSnapshot->Revision;
    bool elementsComplete = true;
    bool hasBorrowDependency = false;
    std::vector<PlaceId> accumulatedReferents;
    std::vector<RootSymbolId> accumulatedRoots;

    for (size_t i = 0; i < arr->Elements.size(); ++i) {
      Expr *elemExpr = arr->Elements[i].get();
      auto item = recordExplicitCedeStage0NonCallPlan(
          exactValue, elemExpr, targetElem,
          TransferDestination::AggregateMember,
          TransferEligibilityContext::AggregateMember,
          "array_element", nullptr, providedSnapshot, {}, std::to_string(i),
          static_cast<unsigned>(groupFacts.Items.size()), !normalSemaValidated,
          normalSemaValidated, elemExpr ? elemExpr->ResolvedType : nullptr, false);
      const auto &prepared = item.Prepared;
      if (!item.admitted() || !prepared.DependencyFactsComplete) {
        elementsComplete = false;
        break;
      }
      if (prepared.Dependency == TransferDependencyKind::Borrowed) {
        hasBorrowDependency = true;
        if (prepared.ReferentPlace)
          accumulatedReferents.push_back(*prepared.ReferentPlace);
        for (const auto &place : prepared.StructuredReferentPlaces)
          accumulatedReferents.push_back(place);
        for (const auto &root : prepared.DependencyRoots)
          accumulatedRoots.push_back(root);
      } else if (prepared.Dependency != TransferDependencyKind::None) {
        elementsComplete = false;
        break;
      }
      for (const auto &storage : prepared.StaticStorageOrigins)
        facts.StaticStorageOrigins.push_back(storage);
      groupFacts.Items.push_back(prepared);
    }

    if (elementsComplete) {
      auto groupPlan = prepareExplicitCedeNonCallGroupPlan(groupFacts);
      if (groupPlan.admitted()) {
        facts.DependencyFactsComplete = true;
        if (hasBorrowDependency) {
          facts.Dependency = TransferDependencyKind::Borrowed;
          facts.StructuredReferentPlaces = std::move(accumulatedReferents);
          facts.DependencyRoots = std::move(accumulatedRoots);
          if (!facts.StructuredReferentPlaces.empty())
            facts.ReferentPlace = facts.StructuredReferentPlaces.front();
        } else {
          facts.Dependency = TransferDependencyKind::None;
          facts.ReferentPlace.reset();
          facts.DependencyRoots.clear();
          facts.StructuredReferentPlaces.clear();
          const bool eligibleTemporary =
              (facts.Ownership == TransferOwnershipKind::OwnedValue ||
               (facts.Ownership == TransferOwnershipKind::PlainValue &&
                facts.CopyProof == TransferCopyProof::ProvenNonCopy) ||
               facts.Ownership == TransferOwnershipKind::UniqueOwner ||
               facts.Ownership == TransferOwnershipKind::SharedOwner ||
               facts.Ownership == TransferOwnershipKind::OwnedCallable);
          facts.TemporaryEligibility = eligibleTemporary
              ? TransferTemporaryEligibility::Eligible
              : TransferTemporaryEligibility::Ineligible;
        }
      } else {
        facts.DependencyFactsComplete = false;
        facts.Eligibility = TransferEligibility::Ineligible;
        facts.TemporaryEligibility = TransferTemporaryEligibility::Ineligible;
      }
    } else {
      facts.DependencyFactsComplete = false;
      facts.Eligibility = TransferEligibility::Ineligible;
      facts.TemporaryEligibility = TransferTemporaryEligibility::Ineligible;
      }
    }
  } else if (auto *repeat = dynamic_cast<RepeatedArrayExpr *>(exactValue)) {
    if (destination == TransferDestination::AggregateMember) {
      facts.DependencyFactsComplete = false;
      facts.Eligibility = TransferEligibility::Ineligible;
      facts.TemporaryEligibility = TransferTemporaryEligibility::Ineligible;
    } else {
      auto targetElem = actualType && actualType->isArray()
          ? actualType->getArrayElementType()
          : (destinationType && destinationType->isArray()
                 ? destinationType->getArrayElementType()
                 : nullptr);
      targetElem = resolveExplicitCedeStage0TypeReadOnly(targetElem);
      Expr *valExpr = repeat->Value.get();
      auto item = recordExplicitCedeStage0NonCallPlan(
          exactValue, valExpr, targetElem,
          TransferDestination::AggregateMember,
          TransferEligibilityContext::AggregateMember,
          "array_element", nullptr, providedSnapshot, {}, "0",
          0, !normalSemaValidated,
          normalSemaValidated, valExpr ? valExpr->ResolvedType : nullptr, false);
      const auto &prepared = item.Prepared;
      if (item.admitted() && prepared.DependencyFactsComplete) {
        facts.DependencyFactsComplete = true;
        if (prepared.Dependency == TransferDependencyKind::Borrowed) {
          facts.Dependency = TransferDependencyKind::Borrowed;
          if (prepared.ReferentPlace) {
            facts.StructuredReferentPlaces.push_back(*prepared.ReferentPlace);
            facts.ReferentPlace = prepared.ReferentPlace;
          }
          for (const auto &place : prepared.StructuredReferentPlaces) {
            facts.StructuredReferentPlaces.push_back(place);
            if (!facts.ReferentPlace) facts.ReferentPlace = place;
          }
          for (const auto &root : prepared.DependencyRoots)
            facts.DependencyRoots.push_back(root);
        } else if (prepared.Dependency == TransferDependencyKind::None) {
          facts.Dependency = TransferDependencyKind::None;
          facts.ReferentPlace.reset();
          facts.DependencyRoots.clear();
          facts.StructuredReferentPlaces.clear();
          const bool eligibleTemporary =
              (facts.Ownership == TransferOwnershipKind::OwnedValue ||
               (facts.Ownership == TransferOwnershipKind::PlainValue &&
                facts.CopyProof == TransferCopyProof::ProvenNonCopy) ||
               facts.Ownership == TransferOwnershipKind::UniqueOwner ||
               facts.Ownership == TransferOwnershipKind::SharedOwner ||
               facts.Ownership == TransferOwnershipKind::OwnedCallable);
          facts.TemporaryEligibility = eligibleTemporary
              ? TransferTemporaryEligibility::Eligible
              : TransferTemporaryEligibility::Ineligible;
        } else {
          facts.DependencyFactsComplete = false;
          facts.Eligibility = TransferEligibility::Ineligible;
          facts.TemporaryEligibility = TransferTemporaryEligibility::Ineligible;
        }
        for (const auto &storage : prepared.StaticStorageOrigins)
          facts.StaticStorageOrigins.push_back(storage);
      } else {
        facts.DependencyFactsComplete = false;
        facts.Eligibility = TransferEligibility::Ineligible;
        facts.TemporaryEligibility = TransferTemporaryEligibility::Ineligible;
      }
    }
  } else if (legacy.Dependency == CallDependencyDisposition::Unclassified &&
             legacy.DependencyPaths.empty() &&
             facts.Ownership == TransferOwnershipKind::OwnedValue) {
    // An owning value with no expression or binding dependency owns its
    // internal storage (for example `string`'s raw buffer).  Raw storage inside
    // an owning aggregate is not by itself a borrow dependency.
    facts.Dependency = TransferDependencyKind::None;
    facts.ReferentPlace.reset();
    facts.DependencyRoots.clear();
    facts.DependencyFactsComplete = true;
    if (facts.SourceCategory == TransferSourceCategory::NoSourcePlace)
      facts.TemporaryEligibility = TransferTemporaryEligibility::Eligible;
  }
  if ((facts.Ownership == TransferOwnershipKind::UniqueOwner ||
       facts.Ownership == TransferOwnershipKind::SharedOwner) &&
      facts.Dependency == TransferDependencyKind::Structural &&
      facts.SourcePlace && facts.ReferentPlace &&
      facts.DependencyRoots.empty() &&
      *facts.SourcePlace == *facts.ReferentPlace) {
    // A handle binding is not borrowed from itself.  Some legacy binding
    // metadata records the freshly constructed owner as its own provenance;
    // when there is no external dependency root, that is ownership of the
    // payload, not a lifetime edge.
    facts.Dependency = TransferDependencyKind::None;
    facts.ReferentPlace.reset();
    facts.DependencyFactsComplete = true;
  }
  if (facts.SourceCategory == TransferSourceCategory::NoSourcePlace) {
    if (auto *unary = dynamic_cast<UnaryExpr *>(exactValue);
        unary && (unary->Op == TokenType::Minus ||
                  unary->Op == TokenType::Bang))
      facts.SourceView = TransferSourceView::DirectValue;
  }
  if (facts.SourceCategory == TransferSourceCategory::NamedSourcePlace &&
      facts.SurfaceSpelling == TransferSurfaceSpelling::Bare &&
      facts.SourcePlace &&
      facts.Eligibility == TransferEligibility::Indeterminate &&
      (facts.CopyProof == TransferCopyProof::ProvenCopy ||
       facts.Ownership == TransferOwnershipKind::BorrowedView ||
       facts.Ownership == TransferOwnershipKind::RawIdentity ||
       facts.Ownership == TransferOwnershipKind::CallableIdentity))
    facts.Eligibility = TransferEligibility::Ineligible;
  if (destination == TransferDestination::Return && CurrentFunction &&
      facts.SourceCategory == TransferSourceCategory::NoSourcePlace &&
      facts.Dependency != TransferDependencyKind::None &&
      facts.Dependency != TransferDependencyKind::Indeterminate &&
      facts.DependencyFactsComplete) {
    if (!facts.DependencyRoots.empty()) {
      facts.DestinationDependencyAccepted = std::all_of(
          facts.DependencyRoots.begin(), facts.DependencyRoots.end(),
          [&](const RootSymbolId &rootId) {
            for (const auto &allowed : declaredReturnDependencies) {
              const auto ceiling = Type::stripMorphology(allowed);
              std::string baseName = ceiling.substr(0, ceiling.find('.'));
              for (const auto &Arg : CurrentFunction->Args) {
                if (Arg.Name == baseName) {
                  AccessPath argPath;
                  argPath.RootName = Arg.Name;
                  argPath.RootLoc = Arg.Loc;
                  std::string origin;
                  if (ModuleScope *module = getLexicalModule(Arg.Loc);
                      module && !module->ShadowCrateId.empty() &&
                      !module->ShadowLogicalModulePath.empty())
                    origin = "crate:" + module->ShadowCrateId +
                             ";module:" + module->ShadowLogicalModulePath;
                  if (origin.empty())
                    origin = stage0FallbackModuleOrigin(Arg.Loc);
                  if (origin.empty())
                    origin = "crate:external;module:source";
                  auto argPlace = stage0PlaceIdentity(argPath, origin);
                  if (argPlace && argPlace->root() == rootId)
                    return true;
                }
              }
            }
            return false;
          });
    } else if (!legacy.DependencyPaths.empty()) {
      facts.DestinationDependencyAccepted = std::all_of(
          legacy.DependencyPaths.begin(), legacy.DependencyPaths.end(),
          [&](const std::string &dependency) {
            const std::string root = Type::stripMorphology(dependency);
            std::string baseRoot = root.substr(0, root.find('.'));
            const FunctionDecl::Arg *matchingArg = nullptr;
            for (const auto &Arg : CurrentFunction->Args) {
              if (Arg.Name == baseRoot) {
                matchingArg = &Arg;
                break;
              }
            }
            if (!matchingArg)
              return false;
            if (CurrentScope) {
              SymbolInfo *depInfo = nullptr;
              std::string actualName;
              if (CurrentScope->findVariableWithDeref(baseRoot, depInfo, actualName) && depInfo) {
                if (!depInfo->IsFunctionParameter || depInfo->DeclLoc != matchingArg->Loc)
                  return false;
              }
            }
            return std::any_of(
                declaredReturnDependencies.begin(),
                declaredReturnDependencies.end(),
                [&](const std::string &allowed) {
                  const auto ceiling = Type::stripMorphology(allowed);
                  return ceiling == root || root.rfind(ceiling + ".", 0) == 0;
                });
          });
    }
  }
  if (bindingBehaviorPlan && normalSemaValidated &&
      facts.SourceCategory == TransferSourceCategory::NoSourcePlace &&
      facts.DependencyFactsComplete &&
      facts.Dependency != TransferDependencyKind::None &&
      facts.Dependency != TransferDependencyKind::Indeterminate)
    facts.DestinationDependencyAccepted = true;
  facts.StructuredBorrowedTemporary =
      destination == TransferDestination::Return && structuredBorrowedTemporary &&
      facts.StructuredReferentPlaces.size() ==
          structuredBorrowedReferents.size() &&
      facts.DependencyFactsComplete &&
      facts.SourceCategory == TransferSourceCategory::NoSourcePlace &&
      facts.Dependency == TransferDependencyKind::Borrowed &&
      facts.Ownership == TransferOwnershipKind::PlainValue &&
      facts.CopyProof == TransferCopyProof::ProvenNonCopy &&
      !facts.CarriesDropLiability && facts.DestinationDependencyAccepted;
  // Re-prepare and validate the exact initializer's field plans against
  // the original pre-mutation snapshot, after normal Sema has succeeded;
  // do not infer dependency freedom from the unique hat or lack of errors.
  if (bindingBehaviorPlan && normalSemaValidated &&
      facts.SourceCategory == TransferSourceCategory::NoSourcePlace &&
      (facts.Ownership == TransferOwnershipKind::UniqueOwner ||
       facts.Ownership == TransferOwnershipKind::SharedOwner)) {
    auto *allocation = dynamic_cast<NewExpr *>(exactValue);
    auto *init = allocation && !allocation->ArraySize
        ? dynamic_cast<InitStructExpr *>(allocation->Initializer.get()) : nullptr;
    auto payload = actualType && (actualType->isUniquePtr() || actualType->isSharedPtr())
        ? std::dynamic_pointer_cast<ShapeType>(actualType->getPointeeType()) : nullptr;
    auto initialized = init ? std::dynamic_pointer_cast<ShapeType>(init->ResolvedType) : nullptr;
    bool explicitFields = init && init->PreExpansionMemberNames &&
        init->PreExpansionMemberNames->size() == init->Members.size();
    if (explicitFields) for (const auto &name : *init->PreExpansionMemberNames)
      explicitFields &= name != "*" && name != ".." && !name.empty();
    bool complete = explicitFields && payload && initialized && payload->Decl &&
        payload->Decl == initialized->Decl &&
        payload->withAttributes(false, payload->IsNullable, payload->IsBlocked)->equals(
            *initialized->withAttributes(false, initialized->IsNullable, initialized->IsBlocked)) &&
        init->Members.size() == payload->Decl->Members.size();
    ExplicitCedeNonCallGroupFacts groupFacts;
    groupFacts.Destination = TransferDestination::AggregateMember;
    groupFacts.ExpectedSnapshotRevision = providedSnapshot->Revision;
    std::set<const ShapeMember *> seen;
    bool borrowedFields = false;
    std::vector<PlaceId> fieldReferents;
    std::vector<RootSymbolId> fieldRoots;
    if (complete) for (const auto &entry : init->Members) {
      auto field = std::find_if(payload->Decl->Members.begin(), payload->Decl->Members.end(),
          [&](const ShapeMember &candidate) {
            return Type::stripMorphology(candidate.Name) == Type::stripMorphology(entry.first);
          });
      const bool wasExplicit = std::any_of(init->PreExpansionMemberNames->begin(),
          init->PreExpansionMemberNames->end(), [&](const std::string &name) {
            return Type::stripMorphology(name) == Type::stripMorphology(entry.first);
          });
      if (!wasExplicit || field == payload->Decl->Members.end() || !seen.insert(&*field).second) {
        complete = false;
        break;
      }
      auto item = recordExplicitCedeStage0NonCallPlan(
          init, entry.second.get(), getPhysicalType(*field),
          TransferDestination::AggregateMember, TransferEligibilityContext::AggregateMember,
          "aggregate", nullptr, providedSnapshot, {}, entry.first,
          static_cast<unsigned>(groupFacts.Items.size()), false, true,
          entry.second->ResolvedType, false);
      const auto &prepared = item.Prepared;
      complete &= item.admitted() && prepared.DependencyFactsComplete && prepared.StaticStorageOrigins.empty();
      if (prepared.Dependency == TransferDependencyKind::Borrowed &&
          prepared.ReferentPlace && !prepared.DependencyRoots.empty()) {
        borrowedFields = true;
        fieldReferents.push_back(*prepared.ReferentPlace);
        fieldReferents.insert(fieldReferents.end(), prepared.StructuredReferentPlaces.begin(),
                             prepared.StructuredReferentPlaces.end());
        fieldRoots.insert(fieldRoots.end(), prepared.DependencyRoots.begin(), prepared.DependencyRoots.end());
      } else {
        complete &= prepared.Dependency == TransferDependencyKind::None &&
            !prepared.ReferentPlace && prepared.DependencyRoots.empty() && prepared.StructuredReferentPlaces.empty();
      }
      groupFacts.Items.push_back(prepared);
    }
    if (complete && prepareExplicitCedeNonCallGroupPlan(groupFacts).admitted()) {
      facts.DependencyFactsComplete = true;
      if (borrowedFields) {
        // This is a dependent allocation, not an independent temporary.
        // Keep the exact validated field origins and the existing lifetime
        // checks; neither the owner hat nor normal Sema success erases them.
        facts.Dependency = TransferDependencyKind::Borrowed;
        if (!facts.ReferentPlace) facts.ReferentPlace = fieldReferents.front();
        facts.StructuredReferentPlaces.insert(facts.StructuredReferentPlaces.end(),
                                             fieldReferents.begin(), fieldReferents.end());
        facts.DependencyRoots.insert(facts.DependencyRoots.end(), fieldRoots.begin(), fieldRoots.end());
        facts.DestinationDependencyAccepted = true;
        facts.TemporaryEligibility = TransferTemporaryEligibility::Ineligible;
      } else {
        facts.Dependency = TransferDependencyKind::None;
        facts.ReferentPlace.reset();
        facts.DependencyRoots.clear();
        facts.TemporaryEligibility = TransferTemporaryEligibility::Eligible;
      }
    }
  }
  // Only consume a completed source-instance summary with discharged proof
  // prerequisites. Preserve any already recorded external dependency and all
  // capability/source/drop checks; the fact does not authorize a transfer.
  if ((bindingBehaviorPlan || returnBehaviorPlan) && normalSemaValidated &&
      facts.SourceCategory == TransferSourceCategory::NoSourcePlace &&
      facts.Ownership == TransferOwnershipKind::UniqueOwner &&
      legacy.DependencyPaths.empty() && facts.DependencyRoots.empty() &&
      !facts.ReferentPlace && facts.StructuredReferentPlaces.empty() &&
      facts.StaticStorageOrigins.empty()) {
    prepareResultIndependence(exactValue);
    auto proof = resultIndependence(exactValue);
    if (proof && proof->RequiredArguments.empty()) {
      facts.Dependency = TransferDependencyKind::None;
      facts.DependencyFactsComplete = true;
      facts.TemporaryEligibility = TransferTemporaryEligibility::Eligible;
    }
  }
  facts.SourceFlowCeiling = facts.ActualCapabilities;
  // OWN-FLOW-01: a fresh whole unique owner derives local H/P from its own
  // declaration. The old binding's local P is not a referent restriction.
  // Reuse the represented ceiling; never apply this to projections/aliases,
  // shared/reference/raw identities. These are facts of the existing checked
  // binding; final admission still waits for normal expression validation.
  Expr *uniqueSource = exactValue;
  if (auto *cede = dynamic_cast<CedeExpr *>(uniqueSource))
    uniqueSource = cede->Value.get();
  if (auto *selector = dynamic_cast<UnaryExpr *>(uniqueSource);
      selector && selector->Op == TokenType::Caret)
    uniqueSource = selector->RHS.get();
  if (destination == TransferDestination::Initialization &&
      facts.SourceView == TransferSourceView::UniqueHandle && facts.SourcePlace &&
      (facts.SurfaceSpelling == TransferSurfaceSpelling::ExplicitCede ||
       facts.SurfaceSpelling == TransferSurfaceSpelling::IntrinsicUniqueMove)) {
    if (auto *variable = dynamic_cast<VariableExpr *>(uniqueSource)) {
      SymbolInfo *binding = nullptr;
      std::string name = variable->Name;
      if (CurrentScope->findVariableWithDeref(name, binding, name) && binding &&
          !binding->IsPlaceAlias && binding->TypeObj && binding->TypeObj->isUniquePtr() &&
          actualType && actualType->isUniquePtr() &&
          actualType->IsNullable == binding->TypeObj->IsNullable &&
          actualType->getPointeeType() && binding->TypeObj->getPointeeType() &&
          actualType->getPointeeType()->equals(*binding->TypeObj->getPointeeType()) &&
          binding->TypeObj->getPointeeType() && !binding->TypeObj->getPointeeType()->IsBlocked &&
          !(binding->HasPayloadFlowCeiling && !binding->PayloadFlowWritable) &&
          !queryExplicitCedeStage0AccessCapabilityReadOnly(uniqueSource).PayloadFlowRestricted) {
        facts.SourceFlowCeiling.HandleRebindable = true;
        facts.SourceFlowCeiling.PayloadWritable = true;
      }
    }
  }
  // Copying a physical scalar (integer / boolean / float) into a writable
  // payload is a value copy, not a handle authority transfer.  Such a value
  // holds no writable handle of its own, so its `PayloadWritable == false` is
  // read as a flow ceiling that forbids the write and the copy is misdiagnosed
  // as a capability mismatch.  Without this the scalar's own ceiling would
  // block the assignment it should not constrain at all.
  //
  // The ownership class `ValueOwnership::Trivial` is deliberately NOT used as
  // the test here: it also covers arrays whose elements are borrowed views,
  // callables and drop-free shapes.  Widening this ceiling for those types
  // would change their authority facts as well, which is outside this fix.
  // Keep the exception to the exact value class this fix was proven on.
  auto scalarSource =
      actualType ? resolveExplicitCedeStage0TypeReadOnly(actualType) : nullptr;
  const bool sourceIsPhysicalScalar =
      scalarSource && !scalarSource->isUnknown() &&
      (scalarSource->isInteger() || scalarSource->isBoolean() ||
       scalarSource->isFloatingPoint());
  if (facts.SourceCategory == TransferSourceCategory::NoSourcePlace ||
      sourceIsPhysicalScalar) {
    facts.SourceFlowCeiling.Complete = true;
    facts.SourceFlowCeiling.HandleRebindable = true;
    facts.SourceFlowCeiling.PayloadWritable = facts.StaticStorageOrigins.empty();
  }
  if (isMemberReferenceConstruction(exactValue)) {
    // A newly constructed reference is not newly writable storage. Its
    // pointee permission comes from the selected field and access path.
    facts.SourceFlowCeiling.PayloadWritable =
        facts.SourceFlowCeiling.PayloadWritable &&
        facts.ActualCapabilities.PayloadWritable;
  }
  if (normalSemaValidated && actualType &&
      (actualType->isRawPointer() || actualType->isReference()) &&
      (dynamic_cast<CallExpr *>(exactValue) || dynamic_cast<MethodCallExpr *>(exactValue)) &&
      (!facts.ActualCapabilities.PayloadWritable || !actualType->getPointeeType() ||
       !actualType->getPointeeType()->IsWritable || actualType->getPointeeType()->IsBlocked)) {
    // Denial only: a readonly returned view cannot gain P from temporary status.
    // Existing false ceilings (including static-source restrictions) stay false.
    facts.SourceFlowCeiling.PayloadWritable = false;
  }
  const auto resolvedDestination =
      destinationType ? resolveExplicitCedeStage0TypeReadOnly(destinationType)
                      : nullptr;
  if (resolvedDestination && !resolvedDestination->isUnknown()) {
    facts.DestinationMorphology = stage0Morphology(resolvedDestination);
    facts.DestinationCapabilities.Complete = true;
    const bool hatted = resolvedDestination->isPointer() ||
                        resolvedDestination->isSmartPointer() ||
                        resolvedDestination->isReference();
    facts.DestinationCapabilities.HandleRebindable =
        hatted && resolvedDestination->IsWritable;
    auto payload =
        hatted ? resolvedDestination->getPointeeType() : resolvedDestination;
    facts.DestinationCapabilities.PayloadWritable =
        payload && payload->IsWritable;
    facts.DestinationFlowCeiling.Complete = true;
    if (destinationValue) {
      const auto capability =
          queryExplicitCedeStage0AccessCapabilityReadOnly(destinationValue);
      facts.DestinationFlowCeiling.HandleRebindable =
          capability.HandleRebindable;
      facts.DestinationFlowCeiling.PayloadWritable = capability.PayloadWritable;
    } else {
      facts.DestinationFlowCeiling = facts.DestinationCapabilities;
    }
    facts.DestinationFactsComplete =
        facts.DestinationMorphology != TransferFormalMorphology::Indeterminate;
  } else {
    facts.DestinationMorphology = TransferFormalMorphology::None;
    facts.DestinationCapabilities.Complete = true;
    facts.DestinationFlowCeiling.Complete = true;
    facts.DestinationFactsComplete = true;
  }
  if (destination == TransferDestination::Assignment && destinationValue) {
    AccessPath destinationPath = makeAccessPath(destinationValue);
    SymbolInfo *aliasCheck = nullptr;
    std::string aliasName;
    if (!CurrentScope ||
        !CurrentScope->findVariableWithDeref(destinationPath.RootName, aliasCheck, aliasName) ||
        !aliasCheck || !aliasCheck->IsPlaceAlias) {
      destinationPath = canonicalizeAccessPath(destinationPath);
    }
    if (bindingBehaviorPlan && destinationPath && !destinationPath.RootLoc.isValid()) {
      SymbolInfo *info = nullptr;
      std::string name;
      if (CurrentScope->findVariableWithDeref(destinationPath.RootName, info, name) && info) {
        destinationPath.RootLoc = info->DeclLoc;
        if (!destinationPath.RootLoc.isValid() && info->ASTPtr)
          destinationPath.RootLoc = static_cast<ASTNode *>(info->ASTPtr)->Loc;
      }
    }
    if (destinationPath && !destinationPath.RootLoc.isValid())
      destinationPath.RootLoc = findPathDeclaration(destinationPath.RootName);
    std::string destinationModuleOrigin;
    if (destinationPath.RootLoc.isValid()) {
      if (ModuleScope *module = getLexicalModule(destinationPath.RootLoc);
          module && !module->ShadowCrateId.empty() &&
          !module->ShadowLogicalModulePath.empty())
        destinationModuleOrigin = "crate:" + module->ShadowCrateId +
                                  ";module:" + module->ShadowLogicalModulePath;
      if (destinationModuleOrigin.empty())
        destinationModuleOrigin =
            stage0FallbackModuleOrigin(destinationPath.RootLoc);
    }
    if (destinationModuleOrigin.empty())
      destinationModuleOrigin = "crate:external;module:source";
    facts.DestinationPlace =
        stage0PlaceIdentity(destinationPath, destinationModuleOrigin);
    Expr *destinationSurface = stage0SurfaceSource(destinationValue);
    if (auto *unary = dynamic_cast<UnaryExpr *>(destinationSurface)) {
      if (unary->Op == TokenType::Caret)
        facts.DestinationView = TransferSourceView::UniqueHandle;
      else if (unary->Op == TokenType::Tilde)
        facts.DestinationView = TransferSourceView::SharedHandle;
      else if (unary->Op == TokenType::Star)
        facts.DestinationView = TransferSourceView::RawHandle;
      else if (unary->Op == TokenType::Ampersand)
        facts.DestinationView = TransferSourceView::ReferenceConstruction;
    } else {
      if (resolvedDestination && resolvedDestination->isUniquePtr())
        facts.DestinationView = TransferSourceView::DereferencedOwningPayload;
      else if (resolvedDestination && resolvedDestination->isSharedPtr())
        facts.DestinationView = TransferSourceView::DereferencedOwningPayload;
      else
        facts.DestinationView = TransferSourceView::DirectValue;
    }
    if (facts.DestinationView == TransferSourceView::UniqueHandle)
      facts.DestinationReachability =
          TransferReachability::RootAndDependentViews;
    else if (facts.DestinationView == TransferSourceView::SharedHandle ||
             facts.DestinationView == TransferSourceView::RawHandle)
      facts.DestinationReachability =
          TransferReachability::BindingAndDependentViews;
    else
      facts.DestinationReachability = TransferReachability::ExactSubtree;
    facts.DestinationFactsComplete =
        facts.DestinationPlace.has_value() &&
        facts.DestinationView != TransferSourceView::Indeterminate;
  }
  Expr *exactSurface = exactValue ? exactValue : value;
  if (!legacy.ExplicitCede) {
    if (auto *unary = dynamic_cast<UnaryExpr *>(exactSurface);
        unary && unary->Op == TokenType::Caret &&
        (destination == TransferDestination::Return ||
         destination == TransferDestination::Assignment ||
         destination == TransferDestination::Initialization)) {
      facts.SurfaceSpelling = TransferSurfaceSpelling::IntrinsicUniqueMove;
      facts.SyntaxPurpose = CedeSyntaxPurpose::None;
      facts.Origin = TransferPlanOrigin::UserSource;
    }
  }
  const SourceLocation recordLocation =
      site->Loc.isValid() ? site->Loc : value->Loc;
  const auto siteFull =
      DiagnosticEngine::SrcMgr
          ? DiagnosticEngine::SrcMgr->getFullSourceLoc(recordLocation)
          : FullSourceLoc{};
  const auto valueFull =
      DiagnosticEngine::SrcMgr
          ? DiagnosticEngine::SrcMgr->getFullSourceLoc(value->Loc)
          : FullSourceLoc{};
  std::string moduleOrigin;
  if (ModuleScope *module = getLexicalModule(recordLocation);
      module && !module->ShadowCrateId.empty() &&
      !module->ShadowLogicalModulePath.empty())
    moduleOrigin = "crate:" + module->ShadowCrateId +
                   ";module:" + module->ShadowLogicalModulePath;
  if (moduleOrigin.empty())
    moduleOrigin = stage0FallbackModuleOrigin(recordLocation);
  if (moduleOrigin.empty())
    moduleOrigin = "crate:external;module:source";
  std::string resolvedGroupIdentity = groupIdentity;
  if (resolvedGroupIdentity.empty())
    resolvedGroupIdentity = makeExplicitCedeStage0NonCallGroupIdentity(
        site->Loc.isValid() ? site : static_cast<ASTNode *>(value), boundary);
  // An empty evidence identity cannot be finalized without conflating unrelated
  // groups.  Keep the local item fail-closed as well as refusing a group token.
  if (resolvedGroupIdentity.empty())
    facts.SourceLivenessComplete = false;
  const std::string resolvedEdge = edge.empty() ? boundary : edge;
  if (facts.CarriesDropLiability &&
      facts.SourceCategory == TransferSourceCategory::NoSourcePlace) {
    if (siteFull.isValid() && valueFull.isValid() && !moduleOrigin.empty()) {
      facts.LiabilityIdentity =
          "temporary-liability:non-call:v2;group:" + resolvedGroupIdentity +
          ";edge:" + resolvedEdge + ";index:" + std::to_string(edgeIndex) +
          ";expr:" + std::to_string(valueFull.Line) + ":" +
          std::to_string(valueFull.Column);
      facts.LiabilityIdentityComplete = true;
    }
  }
  if (returnBehaviorPlan) {
    bool usedCurrentReference = false;
    std::vector<AccessPath> currentOrigins;
    if (!collectActualReturnReferents(exactValue, currentOrigins, nullptr, nullptr,
                                     &usedCurrentReference) && usedCurrentReference) {
      facts.DependencyFactsComplete = false;
      facts.SourceLivenessComplete = false;
    }
  }
  auto plan = completeExplicitCedeStage0CallPlan(
      std::move(facts), actualType, destinationType, false, true, {},
      destination, context, true);
  // Record only; this block does not change plan admission or eligibility.
  if (normalSemaValidated && plan.admitted() && actualType && actualType->isUniquePtr() &&
      plan.Prepared.DependencyFactsComplete && plan.Prepared.Dependency == TransferDependencyKind::None &&
      plan.Prepared.DependencyRoots.empty() && !plan.Prepared.ReferentPlace) {
    if (auto *allocation = dynamic_cast<NewExpr *>(exactValue)) {
      auto proof = std::make_shared<ResultIndependenceFact>();
      proof->ValueType = actualType;
      proof->Scope = CurrentFunction;
      bool complete = true;
      if (auto *init = dynamic_cast<InitStructExpr *>(allocation->Initializer.get())) {
        for (const auto &field : init->Members) {
          if (field.second->ResolvedType && field.second->ResolvedType->isUniquePtr()) {
            auto child = resultIndependence(field.second.get());
            if (!child) { complete = false; break; }
            proof->RequiredArguments.insert(child->RequiredArguments.begin(), child->RequiredArguments.end());
          }
        }
      }
      if (complete) allocation->ResultIndependence = std::move(proof);
    }
  }
  if (validatedCallableBinding && actualType->isDynFn() && plan.admitted() &&
      plan.ValueProduction == TransferValueProduction::CopyIdentity &&
      plan.Source == TransferSourceDisposition::KeepLive) {
    // Reflect the existing, already-validated initializer operation. This
    // changes no admission and does not ask CodeGen to infer or add a retain.
    if (auto *variable = dynamic_cast<VariableDecl *>(site);
        variable && variable->DynFnEnvironment == DynFnEnvironmentDisposition::Retain) {
      plan.Drop = TransferDropDisposition::SharedLiabilityIncremented;
    } else if (dynamic_cast<BinaryExpr *>(site) &&
               destination == TransferDestination::Assignment && destinationValue) {
      // The edge disposition is installed only when the full Sema binding
      // transaction commits. CodeGen consumes that disposition below.
      plan.Drop = TransferDropDisposition::SharedLiabilityIncremented;
    }
  }
  if (!publish) return plan;
  if (deferBareIncompleteEvidence &&
      plan.Rejection == TransferPlanRejection::IncompleteFacts &&
      plan.Prepared.SurfaceSpelling == TransferSurfaceSpelling::Bare &&
      (!plan.Prepared.SourcePlace ||
       plan.Prepared.SourceCategory ==
           TransferSourceCategory::NoSourcePlace))
    return plan;
  if (SemanticEvidence::isCodeGenAuthorityEnabled() && groupIdentity.empty()) {
    Stage0CodeGenAuthority authority;
    authority.Kind = Stage0CodeGenAuthorityKind::NonCallItem;
    authority.RequiresAuthority = requiresStage0CodeGenAuthority(plan);
    authority.SemaValidated = plan.admitted();
    authority.Complete = true;
    authority.DestinationMatching = plan.Destination == destination;
    authority.SnapshotRevision = providedSnapshot->Revision;
    authority.Destination = destination;
    authority.ItemPlan = plan;
    site->Stage0CodeGenAuthorityRequired = authority.RequiresAuthority;
    value->Stage0CodeGenAuthorityRequired = authority.RequiresAuthority;
    site->Stage0Authority = authority;
    value->Stage0Authority = std::move(authority);
  }

  ExplicitCedeStage0TransactionItemRecord item;
  item.Role = boundary;
  item.ActualType = plan.Prepared.ActualTypeKey;
  item.FormalType = plan.Prepared.FormalTypeKey;
  item.FormalContract = toString(plan.Prepared.FormalContract);
  item.Outcome = toString(plan.Outcome);
  item.Rejection = toString(plan.Rejection);
  if (plan.TransferOrigin)
    item.ExactPath = semanticPlaceKey(*plan.TransferOrigin);
  if (plan.Prepared.ReferentPlace)
    item.ReferentPath = semanticPlaceKey(*plan.Prepared.ReferentPlace);
  for (const auto &root : plan.Prepared.DependencyRoots)
    item.DependencyRoots.push_back(root.canonicalKey());
  item.SourceView = toString(plan.TransferOriginView);
  item.SurfaceSpelling = toString(plan.Prepared.SurfaceSpelling);
  item.CopyProof = toString(plan.Prepared.CopyProof);
  item.Eligibility = toString(plan.Prepared.Eligibility);
  item.ObligationBefore = toString(plan.Prepared.ObligationBefore);
  item.Reachability = toString(plan.Reachability);
  item.SourceLiveness = toString(plan.Prepared.SourceLiveness);
  item.HasInitMask = plan.Prepared.InitMaskComplete;
  item.InitMask = plan.Prepared.InitMask;
  item.HasCleanupMask = plan.Prepared.CleanupMaskComplete;
  item.CleanupMask = plan.Prepared.CleanupMask;
  item.LiabilityIdentity = plan.Prepared.LiabilityIdentity;
  item.ValueProduction = toString(plan.ValueProduction);
  item.Source = toString(plan.Source);
  item.Destination = toString(plan.Destination);
  item.Drop = toString(plan.Drop);
  item.SourceObligationAction = toString(plan.ObligationAction);
  item.SourceObligationAfter = toString(plan.ObligationAfter);
  item.DestinationObligationAction = toString(plan.DestinationObligationAction);
  item.DestinationObligationAfter = toString(plan.DestinationObligationAfter);

  ExplicitCedeStage0NonCallRecord record;
  record.RawWriteAuthority = plan.Prepared.RawWriteAuthority;
  if (auto *take = dynamic_cast<RawTakeExpr *>(exactValue);
      take && take->Plan && take->Plan->SemaValidated) {
    record.RawTakeEdge = take->Plan->EdgeIdentity;
    record.RawTakeSlot = take->Plan->SourceSlot.toDebugString();
    record.RawTakeElement = take->Plan->ElementType->toString();
    record.RawTakeProduction = toString(take->Plan->Production);
    record.RawTakeDrop = take->Plan->CarriesDropLiability;
  }
  for (const auto &storage : plan.Prepared.StaticStorageOrigins)
    record.StaticStorageOrigins.push_back(storage.canonicalKey());
  for (const auto &[field, origins] : plan.Prepared.ResultFieldReferents)
    for (const auto &origin : origins)
      record.ResultFieldReferents[field].push_back(semanticPlaceKey(origin));
  for (const auto &[field, origins] : plan.Prepared.ResultFieldStaticStorage)
    for (const auto &origin : origins)
      record.ResultFieldStaticStorage[field].push_back(origin.canonicalKey());
  record.Boundary = boundary;
  record.GroupIdentity = resolvedGroupIdentity;
  record.Edge = resolvedEdge;
  record.EdgeIndex = edgeIndex;
  record.GroupOutcome = toString(plan.Outcome);
  record.GroupRejection = toString(plan.Rejection);
  record.GroupPlanAdmitted = plan.admitted();
  record.PlanOrigin = toString(plan.Prepared.Origin);
  record.SyntaxPurpose = toString(plan.Prepared.SyntaxPurpose);
  record.SourceCategory = toString(plan.Prepared.SourceCategory);
  record.Dependency = toString(plan.Prepared.Dependency);
  record.TypeCompatibility = toString(plan.Prepared.TypeCompatibility);
  record.EligibilityContext = toString(plan.Prepared.EligibilityContext);
  if (plan.Prepared.DestinationPlace)
    record.DestinationExactPath =
        semanticPlaceKey(*plan.Prepared.DestinationPlace);
  record.DestinationView = toString(plan.Prepared.DestinationView);
  record.DestinationReachability =
      toString(plan.Prepared.DestinationReachability);
  record.DestinationMorphology = toString(plan.Prepared.DestinationMorphology);
  record.DestinationCapabilitiesComplete =
      plan.Prepared.DestinationCapabilities.Complete;
  record.DestinationHandleRebindable =
      plan.Prepared.DestinationCapabilities.HandleRebindable;
  record.DestinationPayloadWritable =
      plan.Prepared.DestinationCapabilities.PayloadWritable;
  record.DestinationFlowCeilingComplete =
      plan.Prepared.DestinationFlowCeiling.Complete;
  record.DestinationFlowHandleRebindable =
      plan.Prepared.DestinationFlowCeiling.HandleRebindable;
  record.DestinationFlowPayloadWritable =
      plan.Prepared.DestinationFlowCeiling.PayloadWritable;
  record.SourceFlowCeilingComplete = plan.Prepared.SourceFlowCeiling.Complete;
  record.SourceFlowHandleRebindable =
      plan.Prepared.SourceFlowCeiling.HandleRebindable;
  record.SourceFlowPayloadWritable =
      plan.Prepared.SourceFlowCeiling.PayloadWritable;
  record.PreparedBeforeLegacyMutation = providedSnapshot->Revision != 0;
  record.SnapshotRevision = providedSnapshot->Revision;
  record.Plan = std::move(item);
  SemanticEvidence::recordExplicitCedeStage0NonCall(
      std::move(record), site->Loc.isValid() ? site->Loc : value->Loc);
  return plan;
}

Sema::Stage0CallSnapshot Sema::captureStage0CallSnapshot() {
  Stage0CallSnapshot snapshot;
  snapshot.Revision = ++m_Stage0CallSnapshotRevision;
  snapshot.DiagnosticStart = DiagnosticEngine::records().size();
  snapshot.State = captureAnalysisState();
  return snapshot;
}

void Sema::captureStage0CallArgumentFacts(
    ASTNode *callSite, const std::vector<std::unique_ptr<Expr>> &arguments,
    CallTransferRoute route, Stage0CallSnapshot &snapshot) {
  snapshot.ArgumentFacts.reserve(arguments.size());
  snapshot.ArgumentTypes.reserve(arguments.size());
  for (size_t index = 0; index < arguments.size(); ++index) {
    auto type = queryShadowCallArgumentType(arguments[index].get(), nullptr);
    auto legacy = buildShadowCallTransferPlan(
        callSite, arguments[index].get(), type, nullptr, false, false, false,
        false, false, route, false, CallExecutionBoundary::None,
        static_cast<unsigned>(index + 1),
        static_cast<unsigned>(index + 1));
    snapshot.ArgumentTypes.push_back(type);
    snapshot.ArgumentFacts.push_back(buildExplicitCedeStage0ActualFacts(
        arguments[index].get(), type, legacy, &snapshot.State,
        snapshot.Revision));
  }
}

Sema::Stage0TransactionFinalizer::~Stage0TransactionFinalizer() {
  Owner.finalizeExplicitCedeStage0Transaction(CallSite);
}

void Sema::finalizeExplicitCedeStage0Transaction(ASTNode *callSite) {
  const bool invalidGenericSpecialization =
      m_Stage0InvalidGenericSpecializationCalls.erase(callSite) != 0;
  auto pending = m_Stage0PendingTransactions.find(callSite);
  if (pending == m_Stage0PendingTransactions.end())
    return;
  auto transaction = std::move(pending->second);
  m_Stage0PendingTransactions.erase(pending);
  const auto &diagnostics = DiagnosticEngine::records();
  const bool validationFailed =
      invalidGenericSpecialization ||
      std::any_of(diagnostics.begin() +
                      std::min(transaction.DiagnosticStart, diagnostics.size()),
                  diagnostics.end(), [](const auto &record) {
                    return record.Level == DiagLevel::Error;
                  });
  transaction.Record.ValidationComplete =
      transaction.RouteValidationComplete;
  transaction.Record.CommitAllowed =
      transaction.Record.LocalPlanAdmitted &&
      transaction.Record.ArityComplete &&
      transaction.Record.ValidationComplete &&
      transaction.Record.PreparedBeforeLegacyMutation &&
      transaction.SameSnapshotRevision && !validationFailed;
  if (!transaction.Record.ArityComplete) {
    transaction.Record.Outcome = "Rejected";
    transaction.Record.Rejection = "WholeCallArityIncomplete";
  } else if ((!transaction.Record.ValidationComplete ||
              !transaction.Record.PreparedBeforeLegacyMutation ||
              !transaction.SameSnapshotRevision) &&
             transaction.Record.LocalPlanAdmitted) {
    transaction.Record.Outcome = "Rejected";
    transaction.Record.Rejection = "WholeCallValidationIncomplete";
  } else if (validationFailed && transaction.Record.LocalPlanAdmitted) {
    transaction.Record.Outcome = "Rejected";
    transaction.Record.Rejection = "WholeCallValidationFailed";
  }
  if (SemanticEvidence::isCodeGenAuthorityEnabled() && callSite) {
    Stage0CodeGenAuthority authority;
    authority.Kind = Stage0CodeGenAuthorityKind::CallTransaction;
    authority.RequiresAuthority =
        (transaction.Plan.Receiver &&
         requiresStage0CodeGenAuthority(*transaction.Plan.Receiver)) ||
        std::any_of(transaction.Plan.Arguments.begin(),
                    transaction.Plan.Arguments.end(),
                    requiresStage0CodeGenAuthority);
    authority.SemaValidated = transaction.Record.CommitAllowed;
    authority.Complete = transaction.Record.ArityComplete &&
                         transaction.Record.ValidationComplete &&
                         transaction.Record.PreparedBeforeLegacyMutation &&
                         transaction.SameSnapshotRevision;
    authority.DestinationMatching =
        (!transaction.Plan.Receiver || transaction.Plan.Receiver->Destination ==
                                           TransferDestination::Receiver) &&
        std::all_of(
            transaction.Plan.Arguments.begin(),
            transaction.Plan.Arguments.end(), [](const auto &plan) {
              return plan.Destination == TransferDestination::CalleeParameter ||
                     plan.Destination == TransferDestination::Initialization;
            });
    authority.SnapshotRevision = transaction.Record.SnapshotRevision;
    authority.Route = transaction.Record.Route;
    authority.CallPlan = transaction.Plan;
    callSite->Stage0CodeGenAuthorityRequired = authority.RequiresAuthority;
    callSite->Stage0Authority = authority;

    auto attachItem = [&](Expr *edge, const ExplicitCedePlan &plan) {
      if (!edge)
        return;
      Stage0CodeGenAuthority item;
      item.Kind = Stage0CodeGenAuthorityKind::NonCallItem;
      item.RequiresAuthority = requiresStage0CodeGenAuthority(plan);
      item.SemaValidated = plan.admitted() && authority.SemaValidated;
      item.Complete = authority.Complete;
      item.DestinationMatching =
          plan.Destination == TransferDestination::Receiver ||
          plan.Destination == TransferDestination::CalleeParameter ||
          plan.Destination == TransferDestination::Initialization;
      item.SnapshotRevision = authority.SnapshotRevision;
      item.Route = authority.Route;
      item.Destination = plan.Destination;
      item.ItemPlan = plan;
      edge->Stage0CodeGenAuthorityRequired = item.RequiresAuthority;
      edge->Stage0Authority = std::move(item);
    };
    if (auto *method = dynamic_cast<MethodCallExpr *>(callSite)) {
      if (transaction.Plan.Receiver)
        attachItem(method->Object.get(), *transaction.Plan.Receiver);
      for (size_t index = 0; index < method->Args.size() &&
                             index < transaction.Plan.Arguments.size();
           ++index)
        attachItem(method->Args[index].get(),
                   transaction.Plan.Arguments[index]);
    } else if (auto *call = dynamic_cast<CallExpr *>(callSite)) {
      for (size_t index = 0; index < call->Args.size() &&
                             index < transaction.Plan.Arguments.size();
           ++index)
        attachItem(call->Args[index].get(), transaction.Plan.Arguments[index]);
    }
  }
  SemanticEvidence::recordExplicitCedeStage0Transaction(
      std::move(transaction.Record), getLoc(callSite));
}

void Sema::markExplicitCedeStage0RouteValidationComplete(ASTNode *callSite) {
  auto pending = m_Stage0PendingTransactions.find(callSite);
  if (pending != m_Stage0PendingTransactions.end())
    pending->second.RouteValidationComplete = true;
}

void Sema::recordExplicitCedeStage0GenericResolutionRejection(
    CallExpr *call, const std::string &callee,
    const Stage0CallSnapshot *snapshot, unsigned expectedArgumentCount,
    const char *rejection) {
  if (!SemanticEvidence::isCallTransferShadowEnabled() ||
      m_IsPrecomputingCaptures || !isStage0CallTransferObservationAllowed() ||
      !call || !snapshot)
    return;

  ExplicitCedeStage0TransactionRecord record;
  record.Callee = callee;
  if (SemanticEvidence::isGenericBodyCallQualificationEnabled() &&
      CurrentFunction) {
    auto specialization = InstantiationSemanticKeys.find(CurrentFunction);
    if (specialization != InstantiationSemanticKeys.end())
      record.SpecializationIdentity = specialization->second;
  }
  record.Route = callTransferRouteName(CallTransferRoute::Ordinary);
  record.Outcome = "Rejected";
  record.Rejection = rejection;
  record.LocalPlanAdmitted = false;
  record.CommitAllowed = false;
  record.ArityComplete = call->Args.size() == expectedArgumentCount;
  record.ValidationComplete = false;
  record.PreparedBeforeLegacyMutation = snapshot->Revision != 0;
  record.HasReceiver = false;
  record.SnapshotRevision = snapshot->Revision;
  record.PALRevision = snapshot->Revision;
  record.ExpectedArgumentCount = expectedArgumentCount;
  record.ActualArgumentCount = static_cast<unsigned>(call->Args.size());
  record.ArgumentCount = 0;

  ExplicitCedeWholeCallPlan rejectedPlan;
  rejectedPlan.Outcome = TransferPlanOutcome::Rejected;
  rejectedPlan.Rejection = TransferPlanRejection::IncompleteFacts;
  m_Stage0PendingTransactions[call] = {
      std::move(record), std::move(rejectedPlan), snapshot->DiagnosticStart,
      true, snapshot->Revision != 0};
}

TransferFormalDeclarationFacts Sema::buildStage0FormalDeclarationFacts(
    const FunctionDecl::Arg *formal) {
  TransferFormalDeclarationFacts facts;
  if (!SemanticEvidence::isCallTransferShadowEnabled() ||
      m_IsPrecomputingCaptures)
    return facts;
  if (!formal || !formal->Stage0DeclarationProvenanceComplete)
    return facts;
  facts.Complete = true;
  facts.ContractOrigin =
      formal->Stage0GenericValueRole
          ? TransferFormalContractOrigin::GenericValueDeclaration
          : (formal->Stage0MorphicGenericRole
                 ? TransferFormalContractOrigin::MorphicGenericDeclaration
                 : TransferFormalContractOrigin::ConcreteDeclaration);
  if (formal->Stage0GenericValueRole) {
    facts.DeclaredMorphology = TransferFormalMorphology::DirectValue;
    return facts;
  }
  if (formal->Stage0MorphicGenericRole) {
    facts.DeclaredMorphology = TransferFormalMorphology::Morphic;
    return facts;
  }
  auto declaredType =
      formal->ResolvedType
          ? resolveType(formal->ResolvedType, false)
          : resolveType(Sema::synthesizePhysicalTypeObject(*formal, false),
                        false);
  facts.DeclaredMorphology = stage0Morphology(declaredType);
  facts.Complete = facts.DeclaredMorphology !=
                   TransferFormalMorphology::Indeterminate;
  if (!facts.Complete)
    facts.ContractOrigin = TransferFormalContractOrigin::Indeterminate;
  return facts;
}

TransferFormalDeclarationFacts Sema::buildStage0FormalDeclarationFacts(
    const ExternDecl::Arg *formal) {
  TransferFormalDeclarationFacts facts;
  if (!SemanticEvidence::isCallTransferShadowEnabled() ||
      m_IsPrecomputingCaptures)
    return facts;
  if (!formal || !formal->TypeSyntax)
    return facts;
  auto declaredType =
      formal->ResolvedType
          ? resolveType(formal->ResolvedType, false)
          : resolveType(Sema::synthesizePhysicalTypeObject(*formal, false),
                        false);
  facts.DeclaredMorphology = stage0Morphology(declaredType);
  facts.Complete = facts.DeclaredMorphology !=
                   TransferFormalMorphology::Indeterminate;
  facts.ContractOrigin =
      facts.Complete ? TransferFormalContractOrigin::ConcreteDeclaration
                     : TransferFormalContractOrigin::Indeterminate;
  return facts;
}

void Sema::recordExplicitCedeStage0Transaction(
    ASTNode *callSite, const std::string &callee, CallTransferRoute route,
    std::optional<Stage0CallTransactionItemInput> receiver,
    std::vector<Stage0CallTransactionItemInput> arguments,
    const Stage0CallSnapshot *providedSnapshot,
    unsigned expectedArgumentCount, unsigned actualArgumentCount,
    bool arityComplete) {
  if (!SemanticEvidence::isCallTransferShadowEnabled() ||
      m_IsPrecomputingCaptures || !isStage0CallTransferObservationAllowed())
    return;

  std::optional<Stage0CallSnapshot> ownedSnapshot;
  if (!providedSnapshot) {
    ownedSnapshot = captureStage0CallSnapshot();
    providedSnapshot = &*ownedSnapshot;
  }

  auto temporaryLiabilityIdentity = [&](Expr *expression,
                                        const char *role, unsigned index) {
    SourceLocation callLocation = callSite ? callSite->Loc : SourceLocation{};
    std::string moduleOrigin;
    if (callLocation.isValid()) {
      if (ModuleScope *module = getLexicalModule(callLocation);
          module && !module->ShadowCrateId.empty() &&
          !module->ShadowLogicalModulePath.empty()) {
        moduleOrigin = "crate:" + module->ShadowCrateId +
                       ";module:" + module->ShadowLogicalModulePath;
      }
      if (moduleOrigin.empty())
        moduleOrigin = stage0FallbackModuleOrigin(callLocation);
    }
    if (SemanticEvidence::isGenericBodyCallQualificationEnabled() &&
        CurrentFunction) {
      auto specialization = InstantiationSemanticKeys.find(CurrentFunction);
      if (specialization != InstantiationSemanticKeys.end())
        moduleOrigin = specialization->second;
    }
    if (moduleOrigin.empty() || !DiagnosticEngine::SrcMgr)
      return std::string{};
    const auto call = DiagnosticEngine::SrcMgr->getFullSourceLoc(callLocation);
    const auto source = expression && expression->Loc.isValid()
                            ? DiagnosticEngine::SrcMgr->getFullSourceLoc(
                                  expression->Loc)
                            : FullSourceLoc{};
    if (!call.isValid() || !source.isValid())
      return std::string{};
    return "temporary-liability:v1;" + moduleOrigin + ";call:" +
           std::to_string(call.Line) + ":" + std::to_string(call.Column) +
           ";role:" + role + ";index:" + std::to_string(index) +
           ";expr:" + std::to_string(source.Line) + ":" +
           std::to_string(source.Column);
  };

  auto prepareItem = [&](Stage0CallTransactionItemInput &input,
                         TransferDestination destination,
                         TransferEligibilityContext context,
                         const char *role, unsigned index) {
    if (!input.PreparedActual && input.ArgumentIndex > 0 &&
        input.ArgumentIndex <= providedSnapshot->ArgumentFacts.size()) {
      const size_t snapshotIndex = input.ArgumentIndex - 1;
      const auto &prepared =
          providedSnapshot->ArgumentFacts[snapshotIndex];
      if (prepared && !prepared->ActualTypeKey.empty()) {
        input.PreparedActual = prepared;
        if (!input.ArgumentType &&
            snapshotIndex < providedSnapshot->ArgumentTypes.size())
          input.ArgumentType =
              providedSnapshot->ArgumentTypes[snapshotIndex];
      }
    }
    if (!input.ArgumentType)
      input.ArgumentType =
          queryShadowCallArgumentType(input.Argument, input.FormalType);
    if (!input.PreparedActual) {
      auto legacy = buildShadowCallTransferPlan(
          callSite, input.Argument, input.ArgumentType, input.FormalType,
          input.FormalIsCeded, input.FormalIsInit, input.ActualIsInit, false,
          false, route, false, CallExecutionBoundary::None,
          input.ArgumentIndex, input.FormalIndex);
      input.PreparedActual = buildExplicitCedeStage0ActualFacts(
          input.Argument, input.ArgumentType, legacy,
          &providedSnapshot->State, providedSnapshot->Revision);
    }
    if (input.PreparedActual->CarriesDropLiability &&
        input.PreparedActual->SourceCategory ==
            TransferSourceCategory::NoSourcePlace) {
      input.PreparedActual->LiabilityIdentity =
          temporaryLiabilityIdentity(input.Argument, role, index);
      input.PreparedActual->LiabilityIdentityComplete =
          !input.PreparedActual->LiabilityIdentity.empty();
    }
    return completeExplicitCedeStage0CallPlan(
        *input.PreparedActual, input.ArgumentType, input.FormalType,
        input.FormalIsCeded, input.FormalIsInit, input.FormalDeclaration,
        destination, context);
  };

  ExplicitCedeWholeCallFacts wholeFacts;
  wholeFacts.ExpectedArgumentCount = expectedArgumentCount;
  wholeFacts.ActualArgumentCount = actualArgumentCount;
  wholeFacts.ArityComplete =
      arityComplete && expectedArgumentCount == actualArgumentCount &&
      actualArgumentCount == arguments.size();
  if (receiver)
    wholeFacts.Receiver =
        prepareItem(*receiver, TransferDestination::Receiver,
                    TransferEligibilityContext::Receiver, "receiver", 0)
            .Prepared;
  wholeFacts.Arguments.reserve(arguments.size());
  for (auto &argument : arguments) {
    const bool initialization = argument.FormalIsInit;
    wholeFacts.Arguments.push_back(
        prepareItem(argument,
                    initialization ? TransferDestination::Initialization
                                   : TransferDestination::CalleeParameter,
                    initialization ? TransferEligibilityContext::Initialization
                                   : TransferEligibilityContext::Argument,
                    "argument", argument.ArgumentIndex)
            .Prepared);
  }
  const auto transaction = prepareExplicitCedeWholeCallPlan(wholeFacts);

  auto makeItemRecord = [](const ExplicitCedePlan &plan, std::string role,
                           unsigned index, unsigned formalIndex) {
    ExplicitCedeStage0TransactionItemRecord record;
    record.Role = std::move(role);
    record.Index = index;
    record.FormalIndex = formalIndex;
    record.ActualType = plan.Prepared.ActualTypeKey;
    record.FormalType = plan.Prepared.FormalTypeKey;
    record.FormalContract = toString(plan.Prepared.FormalContract);
    record.Outcome = toString(plan.Outcome);
    record.Rejection = toString(plan.Rejection);
    if (plan.TransferOrigin)
      record.ExactPath = semanticPlaceKey(*plan.TransferOrigin);
    if (plan.Prepared.ReferentPlace)
      record.ReferentPath =
          semanticPlaceKey(*plan.Prepared.ReferentPlace);
    for (const auto &root : plan.Prepared.DependencyRoots)
      record.DependencyRoots.push_back(root.canonicalKey());
    record.SourceView = toString(plan.TransferOriginView);
    record.SurfaceSpelling = toString(plan.Prepared.SurfaceSpelling);
    record.CopyProof = toString(plan.Prepared.CopyProof);
    record.Eligibility = toString(plan.Prepared.Eligibility);
    record.ObligationBefore = toString(plan.Prepared.ObligationBefore);
    record.Reachability = toString(plan.Reachability);
    record.SourceLiveness = toString(plan.Prepared.SourceLiveness);
    record.HasInitMask = plan.Prepared.InitMaskComplete;
    record.InitMask = plan.Prepared.InitMask;
    record.HasCleanupMask = plan.Prepared.CleanupMaskComplete;
    record.CleanupMask = plan.Prepared.CleanupMask;
    record.LiabilityIdentity = plan.Prepared.LiabilityIdentity;
    record.ValueProduction = toString(plan.ValueProduction);
    record.Source = toString(plan.Source);
    record.Destination = toString(plan.Destination);
    record.Drop = toString(plan.Drop);
    record.SourceObligationAction = toString(plan.ObligationAction);
    record.SourceObligationAfter = toString(plan.ObligationAfter);
    record.DestinationObligationAction =
        toString(plan.DestinationObligationAction);
    record.DestinationObligationAfter =
        toString(plan.DestinationObligationAfter);
    return record;
  };

  ExplicitCedeStage0TransactionRecord record;
  record.Callee = callee;
  if (SemanticEvidence::isGenericBodyCallQualificationEnabled() &&
      CurrentFunction) {
    auto specialization = InstantiationSemanticKeys.find(CurrentFunction);
    if (specialization != InstantiationSemanticKeys.end())
      record.SpecializationIdentity = specialization->second;
  }
  record.Route = callTransferRouteName(route);
  record.Outcome = toString(transaction.Outcome);
  record.Rejection = toString(transaction.Rejection);
  record.LocalPlanAdmitted = transaction.admitted();
  record.CommitAllowed = false;
  record.ArityComplete = wholeFacts.ArityComplete;
  record.ValidationComplete = false;
  record.PreparedBeforeLegacyMutation =
      providedSnapshot->Revision != 0 &&
      std::all_of(wholeFacts.Arguments.begin(), wholeFacts.Arguments.end(),
                  [&](const ExplicitCedePreparedFacts &facts) {
                    return facts.SnapshotRevision ==
                           providedSnapshot->Revision;
                  }) &&
      (!wholeFacts.Receiver ||
       wholeFacts.Receiver->SnapshotRevision == providedSnapshot->Revision);
  record.HasReceiver = transaction.Receiver.has_value();
  record.SnapshotRevision = providedSnapshot->Revision;
  record.PALRevision = providedSnapshot->Revision;
  record.ExpectedArgumentCount = expectedArgumentCount;
  record.ActualArgumentCount = actualArgumentCount;
  record.ArgumentCount = static_cast<unsigned>(transaction.Arguments.size());
  if (transaction.Receiver)
    record.Items.push_back(
        makeItemRecord(*transaction.Receiver, "receiver", 0,
                       receiver ? receiver->FormalIndex : 0));
  for (size_t index = 0; index < transaction.Arguments.size(); ++index)
    record.Items.push_back(makeItemRecord(
        transaction.Arguments[index], "argument",
        static_cast<unsigned>(index + 1), arguments[index].FormalIndex));
  const bool sameSnapshotRevision = record.PreparedBeforeLegacyMutation;
  m_Stage0PendingTransactions[callSite] = {
      std::move(record), transaction, providedSnapshot->DiagnosticStart,
      false, sameSnapshotRevision};
}

void Sema::recordExplicitCedeStage0DirectTransaction(
    CallExpr *call, const std::string &callee, FunctionDecl *function,
    ExternDecl *external,
    const std::vector<std::shared_ptr<Type>> &parameterTypes,
    const Stage0CallSnapshot *snapshot, bool arityComplete) {
  if (!SemanticEvidence::isCallTransferShadowEnabled())
    return;
  std::vector<Stage0CallTransactionItemInput> arguments;
  for (size_t index = 0;
       index < call->Args.size() && index < parameterTypes.size(); ++index) {
    Stage0CallTransactionItemInput input;
    input.Argument = call->Args[index].get();
    input.FormalType = parameterTypes[index];
    input.ActualIsInit = call->isInitArgument(index);
    input.ArgumentIndex = static_cast<unsigned>(index + 1);
    input.FormalIndex = static_cast<unsigned>(index + 1);
    if (function && index < function->Args.size()) {
      input.FormalIsCeded = function->Args[index].IsCeded;
      input.FormalIsInit = function->Args[index].IsInit;
      input.FormalDeclaration =
          buildStage0FormalDeclarationFacts(&function->Args[index]);
    } else if (external && index < external->Args.size()) {
      input.FormalIsCeded = external->Args[index].IsCeded;
      input.FormalDeclaration =
          buildStage0FormalDeclarationFacts(&external->Args[index]);
    }
    arguments.push_back(std::move(input));
  }
  const CallTransferRoute route =
      external ? CallTransferRoute::Extern : CallTransferRoute::Ordinary;
  recordExplicitCedeStage0Transaction(
      call, callee, route, std::nullopt, std::move(arguments), snapshot,
      static_cast<unsigned>(parameterTypes.size()),
      static_cast<unsigned>(call->Args.size()), arityComplete);
}

void Sema::recordExplicitCedeStage0IndirectTransaction(
    CallExpr *call, const std::string &callee, CallTransferRoute route,
    const std::vector<std::shared_ptr<Type>> &parameterTypes,
    const std::shared_ptr<Type> &callableType,
    CallableReceiverMode formalReceiverMode,
    const Stage0CallSnapshot *snapshot, bool arityComplete) {
  if (!SemanticEvidence::isCallTransferShadowEnabled())
    return;
  const CallableReceiverMode callerMode =
      snapshot ? snapshot->CallerReceiverMode : call->CallableReceiver;
  std::unique_ptr<Expr> receiverExpression;
  auto callableBinding = std::make_unique<VariableExpr>(callee);
  callableBinding->Loc = call->Loc;
  callableBinding->ResolvedType = callableType;
  if (callerMode == CallableReceiverMode::Consuming)
    receiverExpression =
        std::make_unique<CedeExpr>(std::move(callableBinding));
  else
    receiverExpression = std::move(callableBinding);
  receiverExpression->Loc = call->Loc;
  receiverExpression->ResolvedType = callableType;

  Stage0CallTransactionItemInput receiver;
  receiver.Argument = receiverExpression.get();
  receiver.ArgumentType = callableType;
  receiver.FormalType = callableType;
  receiver.FormalIsCeded =
      formalReceiverMode == CallableReceiverMode::Consuming;

  std::vector<Stage0CallTransactionItemInput> arguments;
  for (size_t index = 0;
       index < call->Args.size() && index < parameterTypes.size(); ++index) {
    Stage0CallTransactionItemInput input;
    input.Argument = call->Args[index].get();
    input.FormalType = parameterTypes[index];
    input.FormalIsCeded =
        parameterTypes[index] && parameterTypes[index]->IsCede;
    input.ActualIsInit = call->isInitArgument(index);
    input.ArgumentIndex = static_cast<unsigned>(index + 1);
    input.FormalIndex = static_cast<unsigned>(index + 1);
    arguments.push_back(std::move(input));
  }
  recordExplicitCedeStage0Transaction(
      call, callee, route, std::move(receiver), std::move(arguments), snapshot,
      static_cast<unsigned>(parameterTypes.size()),
      static_cast<unsigned>(call->Args.size()), arityComplete);
}

void Sema::recordShadowCallTransfer(
    ASTNode *callSite, std::vector<CallTransferPlan> &plans,
    unsigned argumentIndex, unsigned formalIndex, Expr *argument,
    const std::shared_ptr<Type> &argumentType,
    const std::shared_ptr<Type> &destinationType, bool formalIsCeded,
    bool formalIsInit, bool actualIsInit, bool legacyCallerRuleApplied,
    bool legacyCedeExempt, CallTransferRoute route,
    const std::string &callee, const std::string &parameter,
    SourceLocation parameterLoc, bool isAsync,
    CallExecutionBoundary executionBoundary,
    TransferFormalDeclarationFacts formalDeclaration) {
  if (!SemanticEvidence::isCallTransferShadowEnabled() ||
      m_IsPrecomputingCaptures || !isStage0CallTransferObservationAllowed())
    return;
  auto pendingTransaction = m_Stage0PendingTransactions.find(callSite);
  CallTransferPlan plan = buildShadowCallTransferPlan(
      callSite, argument, argumentType, destinationType, formalIsCeded,
      formalIsInit, actualIsInit, legacyCallerRuleApplied, legacyCedeExempt,
      route, isAsync, executionBoundary, argumentIndex, formalIndex);
  if (pendingTransaction != m_Stage0PendingTransactions.end() &&
      argumentIndex > 0 &&
      argumentIndex <= pendingTransaction->second.Plan.Arguments.size()) {
    plan.Stage0Plan =
        pendingTransaction->second.Plan.Arguments[argumentIndex - 1];
  } else {
    ExplicitCedePlan missing;
    missing.Outcome = TransferPlanOutcome::Rejected;
    missing.Rejection =
        TransferPlanRejection::MissingPreMutationTransaction;
    missing.Source = TransferSourceDisposition::NoStateChange;
    missing.Destination = formalIsInit
                              ? TransferDestination::Initialization
                              : TransferDestination::CalleeParameter;
    missing.Prepared.Destination = missing.Destination;
    missing.Prepared.EligibilityContext =
        formalIsInit ? TransferEligibilityContext::Initialization
                     : TransferEligibilityContext::Argument;
    plan.Stage0Plan = std::move(missing);
  }
  auto existing = std::find_if(
      plans.begin(), plans.end(), [&](const CallTransferPlan &candidate) {
        return candidate.ArgumentIndex == argumentIndex &&
               candidate.FormalIndex == formalIndex &&
               candidate.Route == route;
      });
  if (existing == plans.end())
    plans.push_back(plan);
  else
    *existing = plan;

  const ExplicitCedePlan &stage0 = *plan.Stage0Plan;
  const std::string stage0Root =
      stage0.TransferOrigin
          ? stage0.TransferOrigin->root().canonicalKey()
          : std::string{};
  ExplicitCedeStage0ShadowRecord stage0Record;
  stage0Record.PlanOrigin = toString(stage0.Prepared.Origin);
  stage0Record.SyntaxPurpose = toString(stage0.Prepared.SyntaxPurpose);
  stage0Record.SurfaceSpelling = toString(stage0.Prepared.SurfaceSpelling);
  stage0Record.SourceCategory = toString(stage0.Prepared.SourceCategory);
  if (stage0.Prepared.SourcePlace)
    stage0Record.ExactPath = semanticPlaceKey(*stage0.Prepared.SourcePlace);
  if (stage0.Prepared.ReferentPlace)
    stage0Record.ReferentPath =
        semanticPlaceKey(*stage0.Prepared.ReferentPlace);
  if (stage0.Prepared.ReferentPlace)
    stage0Record.ReferentRoot =
        stage0.Prepared.ReferentPlace->root().canonicalKey();
  for (const auto &root : stage0.Prepared.DependencyRoots)
    stage0Record.DependencyRoots.push_back(root.canonicalKey());
  stage0Record.Dependency = toString(stage0.Prepared.Dependency);
  stage0Record.DependencyFactsComplete =
      stage0.Prepared.DependencyFactsComplete;
  stage0Record.ActualType = stage0.Prepared.ActualTypeKey;
  stage0Record.FormalType = stage0.Prepared.FormalTypeKey;
  stage0Record.FormalContract = toString(stage0.Prepared.FormalContract);
  stage0Record.DeclaredFormalMorphology =
      toString(stage0.Prepared.DeclaredFormalMorphology);
  stage0Record.FormalMorphology = toString(stage0.Prepared.FormalMorphology);
  stage0Record.FormalOwnership = toString(stage0.Prepared.FormalOwnership);
  stage0Record.FormalTransferClass =
      toString(stage0.Prepared.FormalTransferClass);
  stage0Record.FormalContractOrigin =
      toString(stage0.Prepared.FormalContractOrigin);
  stage0Record.FormalDeclarationFactsComplete =
      stage0.Prepared.FormalDeclarationFactsComplete;
  stage0Record.FormalCapabilitiesComplete =
      stage0.Prepared.FormalCapabilities.Complete;
  stage0Record.FormalHandleRebindable =
      stage0.Prepared.FormalCapabilities.HandleRebindable;
  stage0Record.FormalPayloadWritable =
      stage0.Prepared.FormalCapabilities.PayloadWritable;
  stage0Record.ActualCapabilitiesComplete =
      stage0.Prepared.ActualCapabilities.Complete;
  stage0Record.ActualHandleRebindable =
      stage0.Prepared.ActualCapabilities.HandleRebindable;
  stage0Record.ActualPayloadWritable =
      stage0.Prepared.ActualCapabilities.PayloadWritable;
  stage0Record.Ownership = toString(stage0.Prepared.Ownership);
  stage0Record.CopyProof = toString(stage0.Prepared.CopyProof);
  stage0Record.Eligibility = toString(stage0.Prepared.Eligibility);
  stage0Record.TemporaryEligibility =
      toString(stage0.Prepared.TemporaryEligibility);
  stage0Record.TypeCompatibility =
      toString(stage0.Prepared.TypeCompatibility);
  stage0Record.EligibilityContext =
      toString(stage0.Prepared.EligibilityContext);
  stage0Record.ObligationBefore =
      toString(stage0.Prepared.ObligationBefore);
  stage0Record.Outcome = toString(stage0.Outcome);
  stage0Record.Rejection = toString(stage0.Rejection);
  stage0Record.ValueProduction = toString(stage0.ValueProduction);
  stage0Record.Source = toString(stage0.Source);
  stage0Record.Destination = toString(stage0.Destination);
  stage0Record.Drop = toString(stage0.Drop);
  stage0Record.ObligationAction = toString(stage0.ObligationAction);
  stage0Record.ObligationAfter = toString(stage0.ObligationAfter);
  stage0Record.DestinationObligationAction =
      toString(stage0.DestinationObligationAction);
  stage0Record.DestinationObligationAfter =
      toString(stage0.DestinationObligationAfter);
  stage0Record.SourceView = toString(stage0.TransferOriginView);
  stage0Record.Reachability = toString(stage0.Reachability);
  stage0Record.SemanticRoot = stage0Root;
  std::string specializationIdentity;
  if (SemanticEvidence::isGenericBodyCallQualificationEnabled() &&
      CurrentFunction) {
    auto specialization = InstantiationSemanticKeys.find(CurrentFunction);
    if (specialization != InstantiationSemanticKeys.end())
      specializationIdentity = specialization->second;
  }
  SemanticEvidence::recordCallTransferShadow(
      callee, std::move(specializationIdentity),
      callTransferRouteName(plan.Route), parameter, argumentIndex, formalIndex,
      callValueCategoryName(plan.ValueCategory),
      plan.ExplicitCede ? "explicit" : "implicit",
      callTransferDispositionName(plan.Transfer),
      callSourceDispositionName(plan.Source),
      callDependencyDispositionName(plan.Dependency),
      callPlaceEligibilityName(plan.PlaceEligibility),
      callDropDispositionName(plan.Drop),
      callExecutionBoundaryName(plan.ExecutionBoundary),
      plan.SourcePlace.RootID, plan.SourcePlace.toLegacyString(),
      plan.SourcePlace.toDebugString(), plan.ReferentPath.toLegacyString(),
      plan.ReferentPath.toDebugString(), plan.DependencyPaths,
      plan.HasCleanupMask, plan.CleanupMask, plan.FormalIsCeded,
      plan.FormalIsInit, plan.ActualIsInit, plan.LegacyCallerRuleApplied,
      plan.LegacyCedeExempt, plan.LegacyMissingCede, plan.IsAsync,
      std::move(stage0Record), argument ? argument->Loc : SourceLocation{},
      parameterLoc);
}

void Sema::validateAtomicOrderingArguments(
    const FunctionDecl *Fn,
    const std::vector<std::unique_ptr<Expr>> &Arguments,
    size_t omittedLeadingArguments) {
  const FunctionDecl *atomicDecl = Fn;
  while (atomicDecl && atomicDecl->TemplateOrigin)
    atomicDecl = atomicDecl->TemplateOrigin;

  const bool trustedAtomicDeclaration =
      atomicDecl && (atomicDecl->IsTrustedAtomicIntrinsic ||
                     TrustedAtomicWrapperDeclarations.count(atomicDecl));
  if (!trustedAtomicDeclaration)
    return;

  std::string atomicOperation = atomicDecl->Name;
  if (atomicOperation.rfind("__toka_atomic_", 0) == 0)
    atomicOperation.erase(0, 14);

  static const std::set<std::string> AtomicOperations = {
      "load",       "store",      "fetch_add", "fetch_sub",
      "fetch_and",  "fetch_or",   "fetch_xor", "swap",
      "compare_exchange", "fence", "fence_acquire", "fence_release"};
  if (!AtomicOperations.count(atomicOperation))
    return;

  static const std::array<const char *, 5> OrderingNames = {
      "Relaxed", "Release", "Acquire", "AcqRel", "SeqCst"};

  auto argumentIndex = [&](size_t formalIndex) -> std::optional<size_t> {
    if (formalIndex < omittedLeadingArguments)
      return std::nullopt;
    const size_t index = formalIndex - omittedLeadingArguments;
    if (index >= Arguments.size())
      return std::nullopt;
    return index;
  };

  auto literalOrderingTag = [&](size_t formalIndex)
      -> std::optional<unsigned> {
    auto index = argumentIndex(formalIndex);
    if (!index)
      return std::nullopt;
    auto *member = dynamic_cast<MemberExpr *>(Arguments[*index].get());
    if (!member || !member->IsStatic || member->Index < 0 ||
        member->Index >= static_cast<int>(OrderingNames.size()) ||
        member->Member != OrderingNames[member->Index] ||
        !member->ResolvedType)
      return std::nullopt;

    auto shape = std::dynamic_pointer_cast<ShapeType>(
        member->ResolvedType->getSoulType());
    if (!shape || !shape->Decl || shape->Decl->Name != "Ordering")
      return std::nullopt;
    return static_cast<unsigned>(member->Index);
  };

  auto rejectOrdering = [&](size_t formalIndex, unsigned tag,
                            const std::string &reason) {
    auto index = argumentIndex(formalIndex);
    if (!index)
      return;
    error(Arguments[*index].get(), DiagID::ERR_ATOMIC_ORDERING_INVALID,
          atomicOperation, OrderingNames[tag], reason);
  };

  if (atomicOperation == "load") {
    if (auto tag = literalOrderingTag(1); tag && (*tag == 1 || *tag == 3))
      rejectOrdering(1, *tag,
                     "load permits Relaxed, Acquire, or SeqCst");
  } else if (atomicOperation == "store") {
    if (auto tag = literalOrderingTag(2); tag && (*tag == 2 || *tag == 3))
      rejectOrdering(2, *tag,
                     "store permits Relaxed, Release, or SeqCst");
  } else if (atomicOperation == "fence") {
    if (auto tag = literalOrderingTag(0); tag && *tag == 0)
      rejectOrdering(
          0, *tag,
          "fence permits Acquire, Release, AcqRel, or SeqCst");
  } else if (atomicOperation == "compare_exchange") {
    auto success = literalOrderingTag(3);
    auto failure = literalOrderingTag(4);
    if (failure && (*failure == 1 || *failure == 3)) {
      rejectOrdering(
          4, *failure,
          "failure ordering permits Relaxed, Acquire, or SeqCst");
    } else if (success && failure) {
      static const bool ValidFailure[5][5] = {
          {true, false, false, false, false},
          {true, false, false, false, false},
          {true, false, true, false, false},
          {true, false, true, false, false},
          {true, false, true, false, true}};
      if (!ValidFailure[*success][*failure])
        rejectOrdering(
            4, *failure,
            std::string("failure ordering must not be stronger than success ordering '") +
                OrderingNames[*success] + "'");
    }
  }
}

// Stage 5c: Object-Oriented Call Expression Check
std::shared_ptr<toka::Type> Sema::checkCallExpr(CallExpr *Call) {
  Call->DynArguments.clear();
  Call->FormatMethods.clear();
  Call->ResolvedCallable.reset();

  Stage0TransactionFinalizer stage0TransactionFinalizer(*this, Call);
  std::optional<Stage0CallSnapshot> stage0CallEntrySnapshot;
  if (SemanticEvidence::isCallTransferShadowEnabled() &&
      !m_IsPrecomputingCaptures && isStage0CallTransferObservationAllowed()) {
    stage0CallEntrySnapshot = captureStage0CallSnapshot();
    stage0CallEntrySnapshot->CallerReceiverMode =
        m_AuditCedeWrappedCalls.count(Call)
            ? CallableReceiverMode::Consuming : Call->CallableReceiver;
    captureStage0CallArgumentFacts(Call, Call->Args,
                                   CallTransferRoute::Ordinary,
                                   *stage0CallEntrySnapshot);
  }

  const size_t d3CallDiagnosticStart =
      m_D3ObservationSession ? DiagnosticEngine::records().size() : 0;
  bool rollbackInvalidSpecializationDescendants = false;
  std::string CallName = Call->Callee;
  std::string OriginalName = CallName;
  std::optional<CallArgumentRollbackGuard> indirectCallRollback;
  // A mangled cache alias has no GenericParams left. Capture before lookup so
  // its persistent validation state can reject the real argument transaction.
  std::optional<CallArgumentRollbackGuard> directArgumentRollback;
  const size_t taskResultDiagnosticStart = DiagnosticEngine::records().size();
  if (InstantiationCache.find(CallName) != InstantiationCache.end())
    directArgumentRollback.emplace(*this, Call->Args, true);

  struct EffectRestorer {
      bool &ref;
      bool oldVal;
      EffectRestorer(bool &r) : ref(r), oldVal(r) {}
      ~EffectRestorer() { ref = oldVal; }
  } _restorer(m_IsConsumingEffect);
  if (CallName == "block_on" || CallName == "std/task::block_on") {
      m_IsConsumingEffect = true;
  }

  auto checkArgumentWithHandleCapture =
      [&](Expr *argument, const std::shared_ptr<toka::Type> &expectedType,
          bool parameterIsUnique,
          bool parameterIsCeded,
          bool referenceWriteRequest = false) -> std::shared_ptr<toka::Type> {
    const bool oldBorrowingSelectedHandle = m_BorrowingSelectedHandle;
    const bool oldExpectedWritability = m_ExpectedWritability;
    auto resolvedExpected = expectedType ? resolveType(expectedType) : nullptr;
    if (referenceWriteRequest || (resolvedExpected && resolvedExpected->isReference() &&
        resolvedExpected->getPointeeType() && resolvedExpected->getPointeeType()->IsWritable))
      m_ExpectedWritability = true;
    if (!parameterIsCeded &&
        (parameterIsUnique ||
         (resolvedExpected && resolvedExpected->isUniquePtr()))) {
      m_BorrowingSelectedHandle = true;
    }
    auto result = expectedType ? checkExpr(argument, expectedType)
                               : checkExpr(argument);
    m_BorrowingSelectedHandle = oldBorrowingSelectedHandle;
    m_ExpectedWritability = oldExpectedWritability;
    return result;
  };

  // Generic bodies keep type-parameter spellings in expression syntax.  If
  // an instantiated parameter names a primitive, normalize the synthetic
  // constructor call (for example the `T(value)` inside `unsafe alloc
  // T(value)`) before the ordinary primitive-constructor path below.
  if (CurrentScope) {
    SymbolInfo typeAlias;
    if (CurrentScope->lookup(CallName, typeAlias) && typeAlias.IsTypeAlias &&
        typeAlias.TypeObj) {
      auto aliasType = resolveType(typeAlias.TypeObj);
      if (auto aliasPrimitive = std::dynamic_pointer_cast<PrimitiveType>(
              aliasType ? aliasType->getSoulType() : nullptr);
          aliasPrimitive &&
          isPrimitiveValueConstructorName(aliasPrimitive->Name)) {
        CallName = aliasPrimitive->Name;
        Call->Callee = CallName;
      }
    }
  }

  // The place constructors are not ordinary functions.  They are admitted
  // only while checking the compiler-recognized next_place provider body and
  // produce the exact internal carrier for its Item morphology.
  if (CallName == "__place_end" || CallName == "__place_hit") {
    const bool isHit = CallName == "__place_hit";
    const bool inProvider = CurrentFunction &&
                            CurrentFunction->Name == "next_place" &&
                            m_QualifiedPlaceIteratorProviders.count(
                                CurrentFunction) != 0;
    if (!inProvider || Call->GenericArgs.size() != 1 ||
        Call->Args.size() != (isHit ? 1u : 0u)) {
      error(Call, DiagID::ERR_PLACE_OUTCOME_INTERNAL_ONLY, CallName);
      return toka::Type::fromString("unknown");
    }

    std::shared_ptr<toka::Type> item;
    if (!Call->GenericArgSyntax.empty() &&
        Call->GenericArgSyntax.front().ArgumentKind ==
            TypeArgumentSyntax::Kind::Type &&
        Call->GenericArgSyntax.front().Type) {
      item = resolveType(
          toka::Type::fromSyntax(Call->GenericArgSyntax.front().Type));
    } else {
      item = resolveType(toka::Type::fromString(Call->GenericArgs.front()));
    }

    if (isHit) {
      Expr *source = Call->Args.front().get();
      if (auto *identity = dynamic_cast<UnaryExpr *>(source);
          identity && identity->Op == TokenType::MorphicIdentity)
        source = identity->RHS.get();
      AccessPath yieldedPath = source ? makeAccessPath(source) : AccessPath{};
      bool admittedRoot = yieldedPath &&
                          Type::stripMorphology(yieldedPath.RootName) ==
                              "self";
      if (!admittedRoot && yieldedPath && CurrentFunction) {
        for (const auto &dependency : CurrentFunction->LifeDependencies) {
          if (Type::stripMorphology(
                  extractPathRoot(dependency)) ==
              Type::stripMorphology(yieldedPath.RootName)) {
            admittedRoot = true;
            break;
          }
        }
      }
      SymbolInfo *rootInfo = nullptr;
      if (admittedRoot && yieldedPath.RootID != 0)
        CurrentScope->findSymbolByID(yieldedPath.RootID, rootInfo);
      if (admittedRoot && !rootInfo) {
        std::string actualRoot = yieldedPath.RootName;
        CurrentScope->findVariableWithDeref(yieldedPath.RootName, rootInfo,
                                            actualRoot);
      }
      admittedRoot = admittedRoot && rootInfo &&
                     rootInfo->IsFunctionParameter;
      if (!source || !yieldedPath || !admittedRoot) {
        error(Call, DiagID::ERR_PLACE_OUTCOME_INTERNAL_ONLY, CallName);
        return toka::Type::fromString("unknown");
      }
      auto yielded = checkExpr(Call->Args.front().get());
      if (!yielded || !item || !yielded->equals(*item)) {
        error(Call, DiagID::ERR_FOR_ALIAS_MORPHOLOGY_MISMATCH,
              yielded ? yielded->toString() : "unknown",
              item ? item->toString() : "unknown");
      }
    }

    return resolveType(std::make_shared<toka::PlaceOutcomeType>(item));
  }

  if (CallName == "__PlaceOutcome") {
    error(Call, DiagID::ERR_PLACE_OUTCOME_INTERNAL_ONLY, CallName);
    return toka::Type::fromString("unknown");
  }

  // 1. Primitives (Constructors/Casts) e.g. i32(42)
  if (isPrimitiveValueConstructorName(CallName)) {
    for (auto &Arg : Call->Args) {
      Arg = foldGenericConstant(std::move(Arg)); // [FIX]
      checkExpr(Arg.get());
    }
    return toka::Type::fromString(CallName);
  }

  // 1b. Comptime compile_error
  if (CallName == "core/comptime::compile_error" || CallName == "compile_error") {
      if (Call->Args.size() == 1) {
          Call->Args[0] = foldGenericConstant(std::move(Call->Args[0]));
          std::string errStr;
          bool hasStr = false;
          if (auto constStr = dynamic_cast<StringExpr*>(Call->Args[0].get())) {
              errStr = constStr->Value;
              hasStr = true;
          } else if (auto constVStr = dynamic_cast<ViewStringExpr*>(Call->Args[0].get())) {
              errStr = constVStr->Value;
              hasStr = true;
          }
          if (hasStr) {
              error(Call, DiagID::ERR_SEMA_COMPILE_TIME_ERROR, errStr);
              return toka::Type::fromString("()");
          }
      }
      error(Call, DiagID::ERR_SEMA_COMPILE_ERROR_REQUIRES_A_STRING_LITERAL);
      return toka::Type::fromString("()");
  }

  // 1c. core/mem::bit_cast intrinsic
  if (CallName == "core/mem::bit_cast" || CallName == "bit_cast") {
      if (Call->Args.size() != 1) {
          error(Call, DiagID::ERR_SEMA_BIT_CAST_REQUIRES_EXACTLY_1_ARGUMENT);
          return toka::Type::fromString("unknown");
      }
      if (Call->GenericArgs.empty()) {
          error(Call, DiagID::ERR_SEMA_BIT_CAST_REQUIRES_THE_TARGET_TYPE_AS_A_GE);
          return toka::Type::fromString("unknown");
      }
      
      auto fromTy = checkExpr(Call->Args[0].get());
      if (!fromTy || fromTy->isUnknown()) {
          return toka::Type::fromString("unknown");
      }
      
      std::string toStr = Call->GenericArgs[0];
      auto toTy = resolveType(toka::Type::fromString(toStr));
      if (!toTy || toTy->isUnknown()) {
          error(Call, DiagID::ERR_SEMA_UNKNOWN_TARGET_TYPE_IN_BIT_CAST, toStr);
          return toka::Type::fromString("unknown");
      }
      
      uint64_t fromSize = getTypeSize(fromTy);
      uint64_t toSize = getTypeSize(toTy);
      if (fromSize != toSize) {
          DiagnosticEngine::report(getLoc(Call), DiagID::ERR_BITCAST_SIZE_MISMATCH,
                                   fromTy->toString(), fromSize, toTy->toString(), toSize);
          HasError = true;
          return toTy;
      }
      
      return toTy;
  }

  // 2. Intrinsics (println, print, String::fmt)
  bool isPrintlnLegacy = (CallName == "println_legacy" || CallName == "std::io::println_legacy" || CallName == "print_legacy" || CallName == "std::io::print_legacy");
  bool isPrintln = (CallName == "println" || CallName == "std::io::println" || CallName == "print" || CallName == "std::io::print");
  bool isStringFmt = (CallName == "String::fmt" || CallName == "std::string::String::fmt" || CallName == "string::fmt" || CallName == "std::string::string::fmt" || CallName == "fmt" || CallName == "std::string::fmt");

  auto bindFormatMethod = [&](size_t index, const std::string &owner, bool formatted) {
    const char *name = formatted ? "to_string_fmt" : "to_string";
    auto methods = MethodDecls.find(owner);
    if (methods != MethodDecls.end()) {
      auto method = methods->second.find(name);
      if (method != methods->second.end() && method->second) {
        Call->FormatMethods[index] = method->second;
        return true;
      }
    }
    error(Call->Args[index].get(), DiagID::ERR_SEMA_TYPE_DOES_NOT_IMPLEMENT_TRAIT_OR_METHOD,
          owner, formatted ? "@ToFormat" : "@ToString", name);
    return false;
  };

  // New non-magical zero-overhead println/print Sema validation
  if (isPrintln) {
      bool visible = false;
      if (CallName == "std::io::println" || CallName == "std::io::print") {
          visible = true;
      } else {
          SymbolInfo *symPtr = nullptr;
          std::string actualCallName = CallName;
          if (CurrentScope->findVariableWithDeref(CallName, symPtr, actualCallName)) {
              visible = true;
              symPtr->HasBeenUsed = true;
              if (symPtr->ImportingDecl) {
                  const_cast<ImportDecl*>(symPtr->ImportingDecl)->HasBeenUsed = true;
              }
          }
      }

      if (!visible) {
          DiagnosticEngine::report(getLoc(Call), DiagID::ERR_UNDECLARED, CallName);
          HasError = true;
          return toka::Type::fromString("unknown");
      }

      if (Call->Args.empty()) {
          error(Call, DiagID::ERR_SEMA_REQUIRES_AT_LEAST_A_FORMAT_STRING_ARGUMEN, CallName);
          return toka::Type::fromString("()");
      }

      Call->Args[0] = foldGenericConstant(std::move(Call->Args[0]));
      checkExpr(Call->Args[0].get());

      std::string fmt = "";
      if (auto *SE = dynamic_cast<StringExpr*>(Call->Args[0].get())) {
          fmt = SE->Value;
      } else if (auto *VSE = dynamic_cast<ViewStringExpr*>(Call->Args[0].get())) {
          fmt = VSE->Value;
      } else {
          error(Call->Args[0].get(), DiagID::ERR_SEMA_FORMAT_ARGUMENT_MUST_BE_A_STRING_LITERAL, CallName);
          return toka::Type::fromString("()");
      }

      std::vector<std::string> formatSpecifiers;
      size_t lastPos = 0;
      while (lastPos < fmt.size()) {
          size_t startPos = fmt.find('{', lastPos);
          if (startPos == std::string::npos) break;
          if (startPos + 1 < fmt.size() && fmt[startPos + 1] == '{') {
              lastPos = startPos + 2;
              continue;
          }
          size_t endPos = fmt.find('}', startPos + 1);
          if (endPos == std::string::npos) break;

          std::string specifier = fmt.substr(startPos + 1, endPos - startPos - 1);
          formatSpecifiers.push_back(specifier);
          lastPos = endPos + 1;
      }

      size_t expectedArgs = formatSpecifiers.size();
      size_t providedArgs = Call->Args.size() - 1;
      if (expectedArgs != providedArgs) {
          error(Call, DiagID::ERR_SEMA_FORMAT_STRING_PLACEHOLDER_COUNT_DOES_NOT, std::to_string(expectedArgs), std::to_string(providedArgs));
          return toka::Type::fromString("()");
      }

      for (size_t i = 1; i < Call->Args.size(); i++) {
          Call->Args[i] = foldGenericConstant(std::move(Call->Args[i]));
          auto argTyObj = checkExpr(Call->Args[i].get());
          if (!argTyObj) continue;

          if (argTyObj->isPointer()) {
              continue;
          }

          std::string argTy = argTyObj->getSoulName();
          auto soulTy = Type::stripMorphology(argTy);

          bool isFmt = false;
          std::string spec = formatSpecifiers[i - 1];
          if (!spec.empty() && spec[0] == ':') {
              isFmt = true;
              spec = spec.substr(1);
          }

          if (soulTy == "String" || soulTy == "string" || soulTy == "str") {
              if (isFmt) {
                  error(Call->Args[i].get(), DiagID::ERR_SEMA_FORMATTED_PRINTING_IS_NOT_YET_SUPPORTED_F);
              }
              continue;
          }

          bool isBuiltinPrintable = (soulTy == "i32" || soulTy == "f64" || soulTy == "bool" || soulTy == "char" || soulTy == "i64" || soulTy == "u32" || soulTy == "u64" || soulTy == "usize" || soulTy == "f32");
          if (isBuiltinPrintable && !isFmt) {
              continue;
          }

          if (!bindFormatMethod(i, soulTy, isFmt))
              return toka::Type::fromString("()");
      }

      return toka::Type::fromString("()");
  }

  bool treatAsIntrinsic = false;
  if ((isPrintlnLegacy || isStringFmt) && !Call->Args.empty()) {
      if (dynamic_cast<StringExpr*>(Call->Args[0].get()) || dynamic_cast<ViewStringExpr*>(Call->Args[0].get())) {
          treatAsIntrinsic = true;
      }
  }

  if (treatAsIntrinsic) {
    bool visible = true;
    if (isPrintlnLegacy) {
      visible = (CallName == "std::io::println_legacy" || CallName == "std::io::print_legacy" || 
                 CallName == "println_legacy" || CallName == "print_legacy");
      if (!visible) {
          SymbolInfo *symPtr = nullptr;
          std::string actualCallName = CallName;
          if (CurrentScope->findVariableWithDeref(CallName, symPtr, actualCallName)) {
              visible = true;
              symPtr->HasBeenUsed = true;
              if (symPtr->ImportingDecl) {
                  const_cast<ImportDecl*>(symPtr->ImportingDecl)->HasBeenUsed = true;
              }
          }
      }
    }
    if (!visible) {
      error(Call, DiagID::ERR_SEMA_REQUIRES_AT_LEAST_A_FORMAT_STRING, CallName);
      return toka::Type::fromString("()");
    }
    for (auto &Arg : Call->Args) {
      Arg = foldGenericConstant(std::move(Arg)); // [FIX]
      checkExpr(Arg.get());
    }
    if (isStringFmt || isPrintlnLegacy) {
      std::vector<std::string> formatSpecifiers;
      std::string fmt;
      if (auto *literal = dynamic_cast<StringExpr *>(Call->Args[0].get()))
          fmt = literal->Value;
      else if (auto *view = dynamic_cast<ViewStringExpr *>(Call->Args[0].get()))
          fmt = view->Value;
      if (!fmt.empty()) {
          size_t lastPos = 0;
          while (lastPos < fmt.size()) {
              size_t startPos = fmt.find('{', lastPos);
              if (startPos == std::string::npos) break;
              if (startPos + 1 < fmt.size() && fmt[startPos + 1] == '{') {
                  lastPos = startPos + 2;
                  continue;
              }
              size_t endPos = fmt.find('}', startPos + 1);
              if (endPos == std::string::npos) break;
              
              std::string specifier = fmt.substr(startPos + 1, endPos - startPos - 1);
              formatSpecifiers.push_back(specifier);
              lastPos = endPos + 1;
          }
      }

      for (size_t i = 1; i < Call->Args.size(); i++) {
        auto argTyObj = Call->Args[i]->ResolvedType;
        std::string argTy = argTyObj ? argTyObj->getSoulName() : "";
        auto soulTy = Type::stripMorphology(argTy);
        
        bool isFmt = false;
        if (i - 1 < formatSpecifiers.size()) {
            std::string spec = formatSpecifiers[i - 1];
            if (!spec.empty() && spec[0] == ':') isFmt = true;
        }

        // [P3] Zero-copy println: Bypass to_string check for string types
        if (soulTy == "String" || soulTy == "string" || soulTy == "str") {
            if (isFmt) {
                error(Call->Args[i].get(), DiagID::ERR_SEMA_FORMATTED_PRINTING_IS_NOT_YET_SUPPORTED_F);
            }
            continue;
        }

        if (!bindFormatMethod(i, soulTy, isFmt))
            return toka::Type::fromString("()");
      }
      auto strTy = resolveType(toka::Type::fromString("string"));
      if (!strTy) strTy = resolveType(toka::Type::fromString("String"));
      if (!strTy) strTy = resolveType(toka::Type::fromString("std::string::String"));
      if (!strTy) strTy = toka::Type::fromString("string");
      return strTy;
    }
    return toka::Type::fromString("()");
  }

  std::shared_ptr<toka::FunctionType> funcType = nullptr;

  // Every callable route has the same consuming-parameter contract.  Static
  // methods and callable values do not reach the ordinary function-call loop,
  // so keep the nullable guard and explicit-transfer checks here rather than
  // letting those alternate routes weaken a declared `cede` parameter.
  auto checkCedeArgument =
      [&](size_t argumentIndex, Expr *argument, const FunctionDecl::Arg &param,
          const std::shared_ptr<Type> &argumentType,
          const std::shared_ptr<Type> &destinationType, unsigned formalIndex,
          CallTransferRoute route, bool isAsync, bool plannedImplicit) {
        const bool namedStage1Source =
            m_EnableStage1ExplicitCallerCede &&
            route == CallTransferRoute::Static && !plannedImplicit &&
            dynamic_cast<CedeExpr *>(argument) == nullptr &&
            isStage1NamedSource(argument);
        const bool isExempt = param.IsCeded && !namedStage1Source &&
                              (canImplicitlyPassToCede(argumentType) ||
                               canPreserveBareSignatureCede(argumentType));
        recordShadowCallTransfer(
            Call, Call->ShadowArgumentTransfers,
            static_cast<unsigned>(argumentIndex + 1), formalIndex, argument,
            argumentType, destinationType, param.IsCeded, param.IsInit,
            Call->isInitArgument(argumentIndex), true, isExempt, route,
            CallName, param.Name, param.Loc, isAsync,
            CallExecutionBoundary::None,
            buildStage0FormalDeclarationFacts(&param));
        if (!param.IsCeded)
          return;

        const bool callerCeded =
            dynamic_cast<CedeExpr *>(argument) != nullptr || plannedImplicit;
        if (callerCeded && isMayZeroRawCedeSource(argument) &&
            !isMayZeroRawCedeDestination(destinationType)) {
          error(argument,
                DiagID::ERR_SEMA_CEDE_MAY_ZERO_RAW_REQUIRES_GUARD);
        }

        if (!callerCeded && !isExempt) {
          error(argument,
                DiagID::ERR_SEMA_ARGUMENT_MUST_BE_EXPLICITLY_PASSED_WITH_2);
          if (param.Loc.isValid())
            DiagnosticEngine::report(param.Loc, DiagID::NOTE_GENERIC,
                                     "cede parameter declared here");
        }
        const std::string subject = getPathString(argument);
        recordDecision(
            argument, SemanticRuleID::OwnCede001,
            SemanticOperation::CedeObligation,
            (!callerCeded && !isExempt) ? SemanticDecision::Reject
                                        : SemanticDecision::Allow,
            (!callerCeded && !isExempt) ? SemanticReason::MissingExplicitCede
                                        : SemanticReason::CedeConsumed,
            subject, param.Name, param.Loc);
        const auto evidenceV2 =
            classifyCedeEvidenceV2(argument, argumentType);
        SemanticEvidence::recordCedeObligation(
            CedeObligationStage::CallerTransfer,
            (!callerCeded && !isExempt) ? CedeObligationStatus::Violated
                                         : CedeObligationStatus::Fulfilled,
            (!callerCeded && !isExempt) ? SemanticReason::MissingExplicitCede
                                         : SemanticReason::CedeConsumed,
            subject, param.Name, getLoc(argument), param.Loc,
            evidenceV2.Spelling, evidenceV2.Transfer, evidenceV2.Source);
      };

  auto isIndependentCedeTransfer = [&](Expr *argument,
                                        const FunctionDecl::Arg &param) {
    return param.IsCeded && dynamic_cast<CedeExpr *>(argument) != nullptr &&
           getPermissionFlow(argument).Kind == PermissionFlowKind::Independent;
  };

  // 3. Resolve Static Methods / Enum Variants
  size_t pos = CallName.find("::");
  if (pos != std::string::npos) {
    std::string RawPrefix = CallName.substr(0, pos);
    SymbolInfo prefixAlias;
    const bool scopedTypeAlias = CurrentScope->lookup(RawPrefix, prefixAlias) &&
        prefixAlias.IsTypeAlias && prefixAlias.TypeObj;
    auto prefixType = toka::Type::fromString(RawPrefix);
    const bool builtinPrimitive = prefixType && prefixType->typeKind == Type::Primitive && !prefixType->isUnknown();
    bool staticTypeVisible = scopedTypeAlias || builtinPrimitive || isTypeNameVisible(RawPrefix, getLoc(Call));
    if (!staticTypeVisible &&
        (ShapeMap.count(RawPrefix) || TypeAliasMap.count(RawPrefix))) {
      DiagnosticEngine::report(getLoc(Call), DiagID::ERR_UNDEFINED_TYPE,
                               RawPrefix);
      HasError = true;
      return toka::Type::fromString("unknown");
    }
    std::string ShapeName = resolveType(RawPrefix);
    // [FIX] resolveType might return a type string "SharedPtr_M_i32" or
    // similar. If it contains sigils, strip them for Map lookup.
    ShapeName = Type::stripMorphology(ShapeName);

    std::string VariantName = CallName.substr(pos + 2);

    auto staticType =
        staticTypeVisible
            ? resolveType(scopedTypeAlias ? prefixAlias.TypeObj : toka::Type::fromString(RawPrefix))
            : nullptr;
    auto staticShapeType = std::dynamic_pointer_cast<ShapeType>(
        staticType ? staticType->getSoulType() : nullptr);
    ShapeDecl *staticShape =
        staticShapeType ? staticShapeType->Decl : nullptr;
    if (!staticShape) {
      staticShape = staticTypeVisible
                        ? findVisibleShapeDecl(ShapeName, getLoc(Call))
                        : nullptr;
    }
    if (!staticShape && staticTypeVisible)
      staticShape = findVisibleShapeDecl(RawPrefix, getLoc(Call));
    const bool primitiveStaticOwner = staticType && staticType->typeKind == Type::Primitive &&
        !staticType->isUnknown() && MethodMap.count(staticType->getSoulName());
    if (staticShape || primitiveStaticOwner) {
      const std::string methodKey =
          staticShape ? (staticShape->CodegenName.empty() ? staticShape->Name
                                                        : staticShape->CodegenName)
                      : staticType->getSoulName();
      // Update CallName and Callee for subsequent lookup and CodeGen
      CallName = methodKey + "::" + VariantName;
      Call->Callee = CallName;

      // Static Method
      if (MethodMap.count(methodKey) &&
          MethodMap[methodKey].count(VariantName)) {
        FunctionDecl *MetAST = nullptr;
        if (MethodDecls.count(methodKey) &&
            MethodDecls[methodKey].count(VariantName)) {
            MetAST = MethodDecls[methodKey][VariantName];
        }
        Call->ResolvedFn = MetAST;
        if (staticShape && !checkVisibility(Call, staticShape)) {
          return Type::fromString("unknown");
        }
        if (MetAST &&
            (getActiveEncapEpoch() == "0.19" || MetAST->isPkg()) &&
            !isDeclAccessible(MetAST, MetAST->Vis, Call->Loc)) {
          error(Call, DiagID::ERR_METHOD_PRIVATE, MetAST->Name, ShapeName,
                getModuleName(CurrentModule));
          return Type::fromString("unknown");
        }
        const size_t staticDiagnosticStart = DiagnosticEngine::records().size();
        if (MetAST && MetAST->IsUnsafe && !m_InUnsafeContext) {
          error(Call, DiagID::ERR_UNSAFE_CALL_REQUIRES_CONTEXT, MetAST->Name);
          if (directArgumentRollback)
            directArgumentRollback->reject();
          return Type::fromString("unknown");
        }
        if (MetAST && MetAST->DeferredJsonBody && !MetAST->DeferredJsonBodyChecked) {
          if (!prepareCallableFactory(MetAST)) {
            error(Call, DiagID::ERR_SEMA_BINDING_TRANSFER_REJECTED,
                  "JsonFactoryBodyUnqualified");
            return Type::fromString("unknown");
          }
        }
        if (MetAST) {
          std::string fnId = !MetAST->CodegenName.empty() ? MetAST->CodegenName : MetAST->Name;
          markHandleGrammarFunctionReachable(fnId);
        }

        if (MetAST) {
            size_t expectedArgs = MetAST->Args.size();
            if (Call->Args.size() != expectedArgs && !MetAST->IsVariadic) {
                if (Call->Args.size() < expectedArgs) {
                    DiagnosticEngine::report(getLoc(Call), DiagID::ERR_SEMA_STATIC_METHOD_EXPECTS_AT_LEAST_ARGUMENTS, MetAST->Name, std::to_string(expectedArgs), std::to_string(Call->Args.size()));
                    HasError = true;
                } else {
                    error(Call, DiagID::ERR_SEMA_TOO_MANY_ARGUMENTS_PROVIDED_CANNOT_ELIDE);
                }
            }
        }

        const bool hasReceiverPoststate = MetAST && std::any_of(
            MetAST->ReturnContract.Routes.begin(),
            MetAST->ReturnContract.Routes.end(),
            [](const ReturnDependencyRouteSyntax &route) {
              return route.Target.Kind ==
                     ReturnDependencyTargetKind::ReceiverPoststate;
            });
        const bool hasExternalRoute = MetAST && std::any_of(
            MetAST->ReturnContract.Routes.begin(),
            MetAST->ReturnContract.Routes.end(),
            [](const ReturnDependencyRouteSyntax &route) {
              if (route.Target.Kind ==
                  ReturnDependencyTargetKind::ReceiverPoststate) return true;
              return route.Target.Kind == ReturnDependencyTargetKind::ReturnValue &&
                  std::any_of(route.Sources.begin(), route.Sources.end(),
                      [](const DependencyPathSyntax &source) {
                        return source.Members.size() == 1 &&
                               source.Members.front() == "external";
                      });
            });

        bool signatureStaticSlice =
            m_EnableSignatureDrivenCallCede && MetAST &&
            Call->Args.size() == MetAST->Args.size() &&
            !Call->Args.empty() && !MetAST->IsVariadic &&
            (MetAST->Effect == EffectKind::None ||
             MetAST->Effect == EffectKind::Async) &&
            !MetAST->ResolvedOutcomeTransition &&
            MetAST->LifeDependencies.empty() &&
            MetAST->MemberDependencies.empty() &&
            std::all_of(MetAST->Args.begin(), MetAST->Args.end(),
                        [](const FunctionDecl::Arg &formal) {
                          return !formal.DefaultValue && !formal.IsInit &&
                                 !formal.IsRebindable &&
                                 !formal.IsValueMutable;
                        }) &&
            std::none_of(Call->IsInitArgument.begin(),
                         Call->IsInitArgument.end(),
                         [](bool value) { return value; }) &&
            !m_IsPrecomputingCaptures && m_D3SpeculativeCallDepth == 0 &&
            CurrentModule && !CurrentModule->IsInterface;
        struct PendingStaticCede {
          size_t Index = 0;
          std::shared_ptr<Type> ArgumentType;
          std::shared_ptr<Type> FormalType;
        };
        std::vector<PendingStaticCede> pendingStaticCedes;
        std::vector<bool> plannedStaticCede(Call->Args.size(), false);
        std::vector<std::pair<AccessPath, size_t>> staticArgumentPaths;
        CallArgumentRollbackGuard staticRollback(*this, Call->Args,
                                                 hasReceiverPoststate);
        std::vector<std::optional<std::set<AccessPath>>> checkedStaticSources(
            Call->Args.size());
        std::vector<bool> staticFormals(Call->Args.size(), false);
        std::vector<std::string> staticNames(Call->Args.size());
        for (size_t index = 0; MetAST && index < Call->Args.size() &&
                               index < MetAST->Args.size();
             ++index) {
          staticFormals[index] = MetAST->Args[index].IsCeded;
          staticNames[index] = MetAST->Args[index].Name;
        }
        if (SemanticEvidence::isCallTransferShadowEnabled() && MetAST) {
          std::vector<Stage0CallTransactionItemInput> transactionArguments;
          for (size_t index = 0; index < Call->Args.size() &&
                                 index < MetAST->Args.size();
               ++index) {
            Stage0CallTransactionItemInput input;
            input.Argument = Call->Args[index].get();
            input.FormalType = MetAST->Args[index].ResolvedType
                                   ? MetAST->Args[index].ResolvedType
                                   : resolveType(
                                         Sema::synthesizePhysicalTypeObject(
                                             MetAST->Args[index]),
                                         false);
            input.FormalIsCeded = MetAST->Args[index].IsCeded;
            input.FormalIsInit = MetAST->Args[index].IsInit;
            input.ActualIsInit = Call->isInitArgument(index);
            input.FormalDeclaration =
                buildStage0FormalDeclarationFacts(&MetAST->Args[index]);
            input.ArgumentIndex = static_cast<unsigned>(index + 1);
            input.FormalIndex = static_cast<unsigned>(index + 1);
            transactionArguments.push_back(std::move(input));
          }
          recordExplicitCedeStage0Transaction(
              Call, CallName, CallTransferRoute::Static, std::nullopt,
              std::move(transactionArguments),
              stage0CallEntrySnapshot ? &*stage0CallEntrySnapshot : nullptr,
              static_cast<unsigned>(MetAST->Args.size()),
              static_cast<unsigned>(Call->Args.size()),
              !MetAST->IsVariadic &&
                  Call->Args.size() == MetAST->Args.size());
        }
        if (!preflightExplicitCallCedeAliases(Call->Args, staticFormals,
                                              staticNames)) {
          markExplicitCedeStage0RouteValidationComplete(Call);
          return toka::Type::fromString("unknown");
        }
        for (size_t i = 0; i < Call->Args.size(); ++i) {
          Call->Args[i] = foldGenericConstant(std::move(Call->Args[i])); // [FIX]
          std::shared_ptr<toka::Type> expectedTy = nullptr;
          if (MetAST && i < MetAST->Args.size()) {
              expectedTy = MetAST->Args[i].ResolvedType;
              if (!expectedTy) {
                std::string tyStr = MetAST->Args[i].Type;
                if (MetAST->Args[i].IsRawPointer) tyStr = "*" + tyStr;
                else if (MetAST->Args[i].IsUnique) tyStr = "^" + tyStr;
                else if (MetAST->Args[i].IsShared) tyStr = "~" + tyStr;
                else if (MetAST->Args[i].IsReference) tyStr = "&" + tyStr;
                expectedTy = resolveType(toka::Type::fromString(tyStr), false);
              }
          }
          bool oldAllowPermissionSuffix = m_AllowPermissionSuffix;
          m_AllowPermissionSuffix =
              hasExplicitCallArgumentWriteSigil(Call->Args[i].get());
          auto argTy = checkArgumentWithHandleCapture(
              Call->Args[i].get(), expectedTy,
              MetAST && i < MetAST->Args.size() && MetAST->Args[i].IsUnique,
              MetAST && i < MetAST->Args.size() && MetAST->Args[i].IsCeded);
          m_AllowPermissionSuffix = oldAllowPermissionSuffix;
          if (MetAST && i < MetAST->Args.size()) {
            const auto &param = MetAST->Args[i];
            if (signatureStaticSlice && param.IsCeded &&
                elaborateSignatureDrivenCedeArgument(Call->Args[i], argTy,
                                                     expectedTy, false, true)) {
              plannedStaticCede[i] = true;
              pendingStaticCedes.push_back({i, argTy, expectedTy});
            }
            AccessPath staticArgPath =
                canonicalizeAccessPath(makeAccessPath(Call->Args[i].get()));
            if (staticArgPath)
              staticArgumentPaths.push_back({staticArgPath, i});
            checkCedeArgument(
                i, Call->Args[i].get(), param, argTy, expectedTy,
                static_cast<unsigned>(i + 1), CallTransferRoute::Static,
                MetAST && MetAST->Effect == EffectKind::Async,
                i < plannedStaticCede.size() && plannedStaticCede[i]);
            AccessCapability declaredCapability =
                getAccessCapability(Call->Args[i].get(), true);
            AccessCapability argCapability =
                getAccessCapability(Call->Args[i].get());
            AccessIntent argIntent = getAccessIntent(Call->Args[i].get());
            const bool paramIsHatted =
                param.IsRawPointer || param.IsUnique || param.IsShared ||
                param.IsReference;
            const bool lacksHandleCapability =
                paramIsHatted && param.IsRebindable &&
                (!declaredCapability.HandleRebindable ||
                 !argCapability.HandleRebindable || !argIntent.HandleRebind);
            const bool lacksPayloadCapability =
                param.IsValueMutable &&
                !isIndependentCedeTransfer(Call->Args[i].get(), param) &&
                (!declaredCapability.PayloadWritable ||
                 !argCapability.PayloadWritable || !argIntent.PayloadWrite);
            if (lacksHandleCapability || lacksPayloadCapability) {
              error(Call->Args[i].get(),
                    DiagID::ERR_SEMA_TYPE_MISMATCH_FOR_ARGUMENT_EXPECTED_GOT,
                    std::to_string(i + 1),
                    expectedTy ? expectedTy->getSoulName()
                               : "capable argument",
                    argTy ? argTy->getSoulName() : "unknown");
            }
            validateCallArgumentMutSigil(Call->Args[i].get(),
                                         param.IsValueMutable, param.Name,
                                         param.Loc, Call->Loc, i);
          }
          if (MetAST && MetAST->Effect == EffectKind::Async &&
              i < MetAST->Args.size()) {
            checkStartBoundaryArgument(
                Call->Args[i].get(), argTy, MetAST->Args[i].IsCeded,
                dynamic_cast<CedeExpr *>(Call->Args[i].get()) != nullptr ||
                    (i < plannedStaticCede.size() && plannedStaticCede[i]),
                MetAST->Args[i].Name);
          }
          if (expectedTy && !isTypeCompatible(expectedTy, argTy)) {
              DiagnosticEngine::report(getLoc(Call->Args[i].get()), DiagID::ERR_TYPE_MISMATCH,
                                       "Argument " + std::to_string(i + 1) + " (actual: " + argTy->getSoulName() + ")", expectedTy->getSoulName(), argTy->getSoulName());
              HasError = true;
          }
          if (hasExternalRoute)
            checkedStaticSources[i] =
                externalValueDependencies(Call->Args[i].get());
        }
        for (size_t left = 0; left < staticArgumentPaths.size(); ++left) {
          for (size_t right = left + 1; right < staticArgumentPaths.size();
               ++right) {
            const auto &[leftPath, leftIndex] = staticArgumentPaths[left];
            const auto &[rightPath, rightIndex] = staticArgumentPaths[right];
            if (!PALCheckerState.pathsOverlap(leftPath, rightPath) ||
                (!plannedStaticCede[leftIndex] &&
                 !plannedStaticCede[rightIndex]))
              continue;
            error(Call->Args[rightIndex].get(),
                  DiagID::ERR_CALL_ARGUMENT_ALIAS_CONFLICT,
                  rightPath.toLegacyString(), leftPath.toLegacyString());
          }
        }
        for (const auto &pending : pendingStaticCedes) {
          AccessPath path = canonicalizeAccessPath(
              makeAccessPath(Call->Args[pending.Index].get()));
          if (path) {
            if (auto conflict = PALCheckerState.verifyInvalidation(path))
              error(Call->Args[pending.Index].get(), DiagID::ERR_MOVE_BORROWED,
                    conflict->displayPath());
          }
        }
        if (!pendingStaticCedes.empty()) {
          const auto &records = DiagnosticEngine::records();
          const bool staticHasError =
              std::any_of(records.begin() +
                              std::min(staticDiagnosticStart, records.size()),
                          records.end(), [](const auto &record) {
                            return record.Level == DiagLevel::Error;
                          });
          if (!staticHasError) {
            for (const auto &pending : pendingStaticCedes)
              elaborateSignatureDrivenCedeArgument(
                  Call->Args[pending.Index], pending.ArgumentType,
                  pending.FormalType, true, true);
          }
        }
        auto resolvedRet =
            MetAST && MetAST->ResolvedReturnType
                ? resolveType(MetAST->ResolvedReturnType)
                : resolveType(toka::Type::fromString(
                      MethodMap[methodKey][VariantName]));

        // Preserve the source receiver substitution for a static factory just
        // as for an instance method. Resolved return types alone have already
        // replaced T, and cannot establish an abstract whole-value contract.
        auto *staticDeclaration = MetAST && MetAST->TemplateOrigin
                                      ? MetAST->TemplateOrigin : MetAST;
        const auto sourceScope = Call->OriginalCallee.rfind("::");
        if (staticShape && staticDeclaration &&
            staticDeclaration->GenericParams.empty() &&
            staticDeclaration->GenericReturnContract &&
            staticDeclaration->Effect == EffectKind::None &&
            sourceScope != std::string::npos) {
          auto ownerSyntax = Type::fromString(Call->OriginalCallee.substr(0, sourceScope));
          auto ownerContract = ownerSyntax ? makeGenericValueContract(
              ownerSyntax->toSyntax(Call->Loc, Call->Loc),
              callableDeclarationGenericNames(CurrentFunction)) : nullptr;
          ShapeMember resultMember;
          resultMember.TypeSyntax = staticDeclaration->GenericReturnContract->Type;
          resultMember.Type = resultMember.TypeSyntax->toCanonicalString();
          resultMember.Loc = staticDeclaration->Loc;
          Call->GenericContract = projectGenericMemberContract(
              ownerContract, staticShape, resultMember);
        }
        
        // [FIX] Check if Static Method is async and wrap in TaskHandle
        if (MetAST && MetAST->Effect == EffectKind::Async) {
            markExplicitCedeStage0RouteValidationComplete(Call);
            return resolveType(std::make_shared<ShapeType>(
                "TaskHandle",
                std::vector<std::shared_ptr<toka::Type>>{resolvedRet}));
        }
        // Static factories carry the same declared formal-to-actual return
        // dependencies as ordinary calls. Preserve those actual roots in a
        // receiving binding instead of making the local result its own origin.
        if (MetAST) {
          MetAST->ResolvedReturnType = resolvedRet;
          Call->ResolvedType = resolvedRet;
          std::vector<AccessPath> returnOrigins;
          if (collectActualReturnReferents(Call, returnOrigins))
            for (const auto &origin : returnOrigins)
              m_LastLifeDependencies.insert(origin.toLegacyString());
        }
        markExplicitCedeStage0RouteValidationComplete(Call);
        if (hasExternalRoute) {
          const auto &records = DiagnosticEngine::records();
          if (std::any_of(records.begin() +
                              std::min(staticDiagnosticStart, records.size()),
                          records.end(), [](const auto &record) {
                            return record.Level == DiagLevel::Error;
                          })) {
            staticRollback.reject();
            return Type::fromString("unknown");
          }
          std::vector<Expr *> actuals;
          actuals.reserve(Call->Args.size());
          for (const auto &argument : Call->Args)
            actuals.push_back(argument.get());
          if (!applyExternalCallEffects(MetAST, actuals,
                                        checkedStaticSources, Call,
                                        resolvedRet)) {
            staticRollback.reject();
            return Type::fromString("unknown");
          }
        }
        return resolvedRet;
      } else {
        // [NEW] Lazy Impl Instantiation
        std::string BaseName = RawPrefix;
        size_t lt = BaseName.find('<');
        if (lt != std::string::npos) {
          BaseName = BaseName.substr(0, lt);
          const std::string implKey = genericImplKey(BaseName, getLoc(Call));
          if (GenericImplMap.count(implKey)) {
            // [FIX] Pass generic arguments to instantiateGenericImpl
            std::vector<std::shared_ptr<toka::Type>> genericArgs;
            if (staticShape && !staticShape->InstantiationArgs.empty())
              genericArgs = staticShape->InstantiationArgs;
            else if (auto parsed = Type::fromString(RawPrefix);
                     auto *ST = dynamic_cast<ShapeType *>(parsed.get()))
              genericArgs = ST->GenericArgs;
            for (auto *ImplTemplate : GenericImplMap[implKey]) {
              instantiateGenericImpl(ImplTemplate, ShapeName, genericArgs,
                                     staticShape);
            }
            // Re-enter the one authoritative static-call path after lazy
            // instantiation. No argument has been checked yet, so this does
            // not replay evaluation or semantic state; it only avoids a
            // second, weaker copy of static argument planning.
            if (MethodMap.count(methodKey) &&
                MethodMap[methodKey].count(VariantName)) {
              Call->ResolvedFn = nullptr;
              Call->Callee = RawPrefix + "::" + VariantName;
              return checkCallExpr(Call);
            }
          }
        }
      }
      // Enum Variant Constructor
      ShapeDecl *SD = staticShape;
      if (SD && SD->Kind == ShapeKind::Enum) {
        for (auto &Memb : SD->Members) {
          if (Memb.Name == VariantName) {
            // Enum Variant Constructor: Variant(Args...) -> ShapeName
            bool hasPayload = !Memb.IsUnitVariant &&
                              (!Memb.SubMembers.empty() || !Memb.Type.empty());
            size_t expectedCount = 0;
            if (!Memb.SubMembers.empty()) {
              expectedCount = Memb.SubMembers.size();
            } else if (!Memb.IsUnitVariant && !Memb.Type.empty()) {
              expectedCount = 1;
            }

            if (!hasPayload) {
              if (!Call->Args.empty()) {
                error(Call, DiagID::ERR_VARIANT_NO_PAYLOAD, VariantName);
              }
            } else if (Call->Args.size() != expectedCount) {
              error(Call, DiagID::ERR_VARIANT_ARG_MISMATCH, VariantName,
                    expectedCount, Call->Args.size());
            }

            for (size_t i = 0; i < Call->Args.size(); ++i) {
              auto &Arg = Call->Args[i];
              Arg = foldGenericConstant(std::move(Arg)); // [FIX]
              m_LastBorrowSource.clear();
              auto argType = checkExpr(Arg.get());
              std::shared_ptr<Type> payloadType;
              if (!Memb.SubMembers.empty() && i < Memb.SubMembers.size())
                payloadType = getPhysicalType(Memb.SubMembers[i]);
              else if (!Memb.Type.empty())
                payloadType = getPhysicalType(Memb);
              if (Call->ArgumentTransfers.size() != Call->Args.size())
                Call->ArgumentTransfers.assign(
                    Call->Args.size(), AggregateTransferKind::Unqualified);
              Call->ArgumentTransfers[i] =
                  qualifyAggregateTransfer(Arg.get(), payloadType);
              if (payloadType)
                payloadType = resolveType(payloadType, false);
              if (payloadType && payloadType->isRawPointer() &&
                  isUnnarrowedBareNullableRawExpr(Arg.get())) {
                error(Arg.get(), DiagID::ERR_MORPHOLOGY_MISMATCH,
                      payloadType->IsNullable ? "?" : "*", "value");
              }
              const bool payloadReceivesOwnedValue =
                  (payloadType && payloadType->requiresExplicitOwnershipTransfer(this)) ||
                  (Arg->ResolvedType && Arg->ResolvedType->requiresExplicitOwnershipTransfer(this));
              if (payloadReceivesOwnedValue &&
                  !dynamic_cast<CedeExpr *>(Arg.get()) &&
                  Call->ArgumentTransfers[i] != AggregateTransferKind::MoveOwned) {
                Expr *directSource = Arg.get();
                while (auto *cast = dynamic_cast<CastExpr *>(directSource))
                  directSource = cast->Expression.get();
                const bool isOwnedLValueSource =
                    static_cast<bool>(makeAccessPath(directSource));
                if (isOwnedLValueSource) {
                  const std::string sourceName = ownershipSourceLabel(directSource);
                  error(Arg.get(),
                        DiagID::ERR_SEMA_FIELD_INITIALIZER_MUST_BE_EXPLICITLY_CEDED,
                        VariantName, sourceName, sourceName);
                }
              }
              if (!m_LastBorrowSource.empty())
                m_LastLifeDependencies.insert(m_LastBorrowSource);
              if (payloadType && isTaskLifetimeCarryingType(payloadType)) {
                std::set<std::string> fieldMemberDeps;
                bool hasUnknownFieldSource = false;
                collectConsumingExpressionDependencies(Arg.get(), fieldMemberDeps, hasUnknownFieldSource);
                m_LastLifeDependencies.insert(fieldMemberDeps.begin(), fieldMemberDeps.end());
                m_LastFieldDependencies[Memb.Name].insert(fieldMemberDeps.begin(), fieldMemberDeps.end());
              }
            }

            // Set ResolvedShape for CodeGen
            Call->ResolvedShape = SD;
            Call->MatchedMemberIdx = static_cast<int>(&Memb - SD->Members.data());
            auto result = std::make_shared<toka::ShapeType>(ShapeName);
            result->resolve(SD);
            return result;
          }
        }
      }
      // If we are here, it means we found the Shape but not the
      // Method/Variant
      error(Call, DiagID::ERR_SEMA_STATIC_METHOD_OR_VARIANT_NOT_FOUND_IN_SHA, VariantName, ShapeName);
      return toka::Type::fromString("unknown");
    }
  }
  // 4. Regular Function Lookup
  FunctionDecl *Fn = nullptr;
  ExternDecl *Ext = nullptr;
  ShapeDecl *Sh = nullptr; // Constructor
  bool d3CandidateProbeObserved = false;

  // A generic body retains its type-parameter spelling and resolves it
  // through the exact alias installed by the instantiation scope.  Constructor
  // calls such as `T(..)` must therefore consult that alias before treating
  // the callee as an ordinary value/function name.
  if (CurrentScope) {
    SymbolInfo typeAlias;
    if (CurrentScope->lookup(CallName, typeAlias) && typeAlias.IsTypeAlias &&
        typeAlias.TypeObj) {
      auto aliasType = resolveType(typeAlias.TypeObj);
      if (auto aliasShape = std::dynamic_pointer_cast<ShapeType>(
              aliasType ? aliasType->getSoulType() : nullptr)) {
        if (aliasShape->Decl) {
          Sh = aliasShape->Decl;
          CallName = aliasShape->Decl->CodegenName.empty()
                         ? aliasShape->Decl->Name
                         : aliasShape->Decl->CodegenName;
          Call->Callee = CallName;
        }
      }
    }
  }

  auto functionAcceptsCall = [&](FunctionDecl *Candidate) -> bool {
    D3SpeculativeCallScope speculativeScope(m_D3SpeculativeCallDepth);
    d3CandidateProbeObserved = true;
    if (!Candidate) {
      return false;
    }
    if (!Candidate->GenericParams.empty() || !Call->GenericArgs.empty()) {
      return false;
    }

    size_t provided = Call->Args.size();
    size_t params = Candidate->Args.size();
    size_t required = params;
    while (required > 0 && Candidate->Args[required - 1].DefaultValue) {
      --required;
    }

    if (provided < required) {
      return false;
    }
    if (!Candidate->IsVariadic && provided > params) {
      return false;
    }

    struct FlowSnapshot {
      Scope *ScopePtr;
      std::map<std::string, bool> Moved;
      std::map<std::string, ExactPlaceFacts> ExactPlaces;
    };
    std::vector<FlowSnapshot> flowSnapshot;
    for (Scope *scope = CurrentScope; scope; scope = scope->Parent) {
      std::map<std::string, bool> moved;
      std::map<std::string, ExactPlaceFacts> exactPlaces;
      for (const auto &entry : scope->Symbols) {
        moved[entry.first] = entry.second.Moved;
        exactPlaces[entry.first] = entry.second.ExactPlace;
      }
      flowSnapshot.push_back(
          {scope, std::move(moved), std::move(exactPlaces)});
    }

    auto restoreFlow = [&]() {
      for (auto &entry : flowSnapshot) {
        Scope *scope = entry.ScopePtr;
        for (const auto &moved : entry.Moved) {
          auto it = scope->Symbols.find(moved.first);
          if (it != scope->Symbols.end()) {
            it->second.Moved = moved.second;
          }
        }
        for (const auto &exactPlace : entry.ExactPlaces) {
          auto it = scope->Symbols.find(exactPlace.first);
          if (it != scope->Symbols.end()) {
            it->second.ExactPlace = exactPlace.second;
            it->second.InitMask =
                exactPlace.second.applyToLegacyInitMask(it->second.InitMask);
          }
        }
      }
    };

    bool accepts = true;
    size_t fixedCount = std::min(provided, params);
    for (size_t i = 0; i < fixedCount; ++i) {
      auto expectedType =
          resolveType(Sema::synthesizePhysicalTypeObject(Candidate->Args[i]));
      if (Candidate->Args[i].IsInit) {
        if (!Call->isInitArgument(i) ||
            !dynamic_cast<VariableExpr *>(Call->Args[i].get())) {
          accepts = false;
          break;
        }
        continue;
      }
      if (Call->isInitArgument(i)) {
        accepts = false;
        break;
      }
      bool oldAllowPermissionSuffix = m_AllowPermissionSuffix;
      m_AllowPermissionSuffix =
          hasExplicitCallArgumentWriteSigil(Call->Args[i].get());
      auto argType = checkArgumentWithHandleCapture(
          Call->Args[i].get(), expectedType, Candidate->Args[i].IsUnique,
          Candidate->Args[i].IsCeded);
      m_AllowPermissionSuffix = oldAllowPermissionSuffix;
      if (!expectedType || !argType || expectedType->isUnknown() ||
          argType->isUnknown()) {
        continue;
      }
      if (!isTypeCompatible(expectedType, argType)) {
        accepts = false;
        break;
      }
    }
    restoreFlow();
    return accepts;
  };

  bool d4InfrastructureFailed = false;
  auto pickModuleFunction = [&](ModuleScope *Target, const std::string &Name,
                                FunctionDecl *Fallback) -> FunctionDecl * {
    auto captureParent = [&]() {
      D4ProbeParentSentinel sentinel;
      sentinel.NextNodeSerial = ASTNode::NextNodeSerial;
      sentinel.NextSymbolId = Scope::NextSymbolID;
      sentinel.DiagnosticErrorCount = DiagnosticEngine::ErrorCount;
      sentinel.DiagnosticRecordCount = DiagnosticEngine::records().size();
      sentinel.Evidence = SemanticEvidence::auditState();
      sentinel.CallResolvedFunction =
          reinterpret_cast<uintptr_t>(Call->ResolvedFn);
      if (!Call->Args.empty() && Call->Args[0]) {
        sentinel.ActualResolvedType =
            reinterpret_cast<uintptr_t>(Call->Args[0]->ResolvedType.get());
        if (auto *variable =
                dynamic_cast<VariableExpr *>(Call->Args[0].get())) {
          SymbolInfo *info = nullptr;
          Scope *scope = nullptr;
          std::string actualName;
          if (CurrentScope->findVariableWithDerefScope(
                  variable->Name, info, actualName, scope) &&
              info) {
            sentinel.SourceSymbolId = info->SymbolID;
            sentinel.SourceBinding = reinterpret_cast<uintptr_t>(info);
            sentinel.SourceAST = reinterpret_cast<uintptr_t>(info->ASTPtr);
            sentinel.SourceInitMask = info->InitMask;
            sentinel.SourceMoved = info->Moved;
            sentinel.SourceUsed = info->HasBeenUsed;
            sentinel.SourceMutated = info->HasBeenMutated;
            sentinel.SourcePlaceState = d3PlaceStateName(info->placeFact());
            sentinel.SourceBorrowedPath = info->BorrowedPath.toDebugString();
            sentinel.SourceDependencies.assign(info->LifeDependencySet.begin(),
                                               info->LifeDependencySet.end());
            AccessPath path;
            path.RootID = info->SymbolID;
            path.RootName = actualName;
            path.RootLoc = info->DeclLoc;
            sentinel.SourcePALState =
                d3PALStateName(PALCheckerState.getState(path));
          }
        }
      }
      sentinel.CopyProofCount = Slice4CopyProofs.size();
      sentinel.CopyFactCount = CopyProofMap.size();
      sentinel.InstantiationCount = InstantiationCache.size();
      sentinel.GenericShapeCount = GenericShapeCache.size();
      if (m_D3ObservationSession) {
        sentinel.D3ConsideredCount =
            m_D3ObservationSession->consideredCallCount();
        sentinel.D3FactoryCount =
            m_D3ObservationSession->factoryInvocationCount();
      }
      return sentinel;
    };

    const D4ProbeParentSentinel parentBefore = captureParent();
    auto makeAuditRecord = [&]() {
      auto location = makeD3SourceLocation(Call->Loc);
      D4ProbeAuditRecord record;
      record.Location = {location.File, location.Line, location.Column};
      record.Callee = Name;
      const auto parentAfter = captureParent();
      record.ParentUnchanged = parentBefore == parentAfter;
      record.DifferingParentFields =
          differingD4ProbeParentFields(parentBefore, parentAfter);
      return record;
    };
    auto auditExclusion = [&](D4ProbeExclusionReason reason) {
      if (!m_D4ProbeAuditSession)
        return;
      D4ProbeAuditRecord record = makeAuditRecord();
      record.Exclusion = reason;
      m_D4ProbeAuditSession->append(std::move(record));
    };
    auto infrastructureFailure = [&](D4ProbeInfrastructureError failure,
                                     const std::string &message) {
      d4InfrastructureFailed = true;
      if (m_D4ProbeAuditSession)
        m_D4ProbeAuditSession->appendInfrastructureFailure(
            failure, makeAuditRecord());
      error(Call, DiagID::ERR_GENERIC_SEMA, message);
      return static_cast<FunctionDecl *>(nullptr);
    };
    if (!Target) {
      auditExclusion(D4ProbeExclusionReason::WrongRoute);
      return Fallback;
    }
    auto it = Target->FunctionOverloads.find(Name);
    if (it == Target->FunctionOverloads.end() || it->second.empty()) {
      auditExclusion(D4ProbeExclusionReason::NotOverloaded);
      return Fallback;
    }

    auto runLegacyProbe = [&]() -> std::pair<FunctionDecl *, size_t> {
      const size_t diagnosticStart = DiagnosticEngine::records().size();
      FunctionDecl *match = nullptr;
      size_t matchCount = 0;
      for (auto *Candidate : it->second) {
        if (functionAcceptsCall(Candidate)) {
          match = Candidate;
          ++matchCount;
        }
      }
      return {matchCount == 1 ? match : Fallback,
              DiagnosticEngine::records().size() - diagnosticStart};
    };

    if (it->second.size() < 2) {
      auditExclusion(D4ProbeExclusionReason::NotOverloaded);
      return runLegacyProbe().first;
    }
    d3CandidateProbeObserved = true;

    std::optional<D4ProbeExclusionReason> exclusion;
    if (SemanticEvidence::isEnabled()) {
      exclusion = D4ProbeExclusionReason::ContractUnsupported;
    } else if (!Call->GenericArgs.empty() || m_IsPrecomputingCaptures ||
               m_D3SpeculativeCallDepth != 0 || m_ClosureCaptureRootScope) {
      exclusion = D4ProbeExclusionReason::GenericOrContextual;
    } else if (Call->Args.size() != 1 || Call->isInitArgument(0)) {
      exclusion = D4ProbeExclusionReason::ArityOrDefault;
    }

    auto *actual = !exclusion
                       ? dynamic_cast<VariableExpr *>(Call->Args[0].get())
                       : nullptr;
    SymbolInfo *sourceInfo = nullptr;
    Scope *sourceScope = nullptr;
    std::string actualName;
    if (!exclusion && (!actual || actual->IsRawPointer || actual->IsUnique ||
                       actual->IsShared || actual->IsValueMutable ||
                       actual->IsValueNullable || actual->IsValueBlocked ||
                       actual->IsImplicitDeref)) {
      exclusion = D4ProbeExclusionReason::HandleOrPermission;
    }
    if (!exclusion &&
        (!CurrentScope->findVariableWithDerefScope(actual->Name, sourceInfo,
                                                   actualName, sourceScope) ||
         !sourceInfo || !sourceScope || sourceScope->Depth == 0 ||
         !sourceInfo->IsDeclaredVariable || sourceInfo->IsPlaceAlias ||
         !hasExactlyPlaceState(sourceInfo->placeFact(), PlaceState::Live))) {
      exclusion = D4ProbeExclusionReason::NonLocalOrNonLivePlace;
    }
    if (!exclusion &&
        (sourceInfo->Permission.Morphology != BindingMorphology::None ||
         sourceInfo->Permission.IdentityRebindable ||
         sourceInfo->Permission.IdentityMayBeZero ||
         sourceInfo->Permission.IdentityBlocked ||
         sourceInfo->Permission.SoulWritable ||
         sourceInfo->Permission.SoulBlocked ||
         sourceInfo->Permission.MorphicExempt ||
         sourceInfo->IsDeclaredMutable || sourceInfo->IsRebindable ||
         sourceInfo->HasPayloadFlowCeiling)) {
      exclusion = D4ProbeExclusionReason::HandleOrPermission;
    }
    if (!exclusion &&
        (!sourceInfo->LifeDependencySet.empty() || sourceInfo->BorrowedPath ||
         !sourceInfo->ConditionalTodoIds.empty())) {
      exclusion = D4ProbeExclusionReason::PALOrDependencyConflict;
    }

    AccessPath sourcePath;
    if (!exclusion) {
      sourcePath.RootID = sourceInfo->SymbolID;
      sourcePath.RootName = actualName;
      sourcePath.RootLoc = sourceInfo->DeclLoc;
      if (PALCheckerState.verifyAccess(sourcePath))
        exclusion = D4ProbeExclusionReason::PALOrDependencyConflict;
    }

    std::shared_ptr<ShapeType> actualShape;
    if (!exclusion) {
      const std::string actualSoul =
          sourceInfo->TypeObj
              ? Type::stripMorphology(sourceInfo->TypeObj->getSoulName())
              : "";
      if (actualSoul == "str" || actualSoul == "bytes" ||
          actualSoul.rfind("__Toka_Anon_Rec_", 0) == 0) {
        exclusion = D4ProbeExclusionReason::NonDirectNominalActual;
      } else if (sourceInfo->TypeObj &&
                 (sourceInfo->TypeObj->isBoolean() ||
                  sourceInfo->TypeObj->isInteger() ||
                  sourceInfo->TypeObj->isFloatingPoint())) {
        exclusion = D4ProbeExclusionReason::PrimitiveOrAlias;
      } else {
        actualShape = std::dynamic_pointer_cast<ShapeType>(sourceInfo->TypeObj);
      }
      if (!exclusion && actualShape && !actualShape->VariantSuffix.empty()) {
        exclusion = D4ProbeExclusionReason::VariantOrRefinedNominal;
      } else if (!exclusion && (!actualShape || !actualShape->Decl ||
                                !actualShape->Decl->NominalId ||
                                !actualShape->GenericArgs.empty() ||
                                !actualShape->Decl->GenericParams.empty() ||
                                actualShape->Decl->InstantiationTemplate)) {
        exclusion = D4ProbeExclusionReason::NonDirectNominalActual;
      } else if (!exclusion &&
                 (actualShape->IsWritable || actualShape->IsNullable ||
                  actualShape->IsBlocked || actualShape->IsCede)) {
        exclusion = D4ProbeExclusionReason::AttributesOrConversion;
      }
    }

    if (!exclusion) {
      bool directSyntax = false;
      if (sourceInfo->IsFunctionParameter && CurrentFunction) {
        for (const auto &parameter : CurrentFunction->Args) {
          if (Type::stripMorphology(parameter.Name) !=
              Type::stripMorphology(actualName))
            continue;
          const std::string sourceType = Type::stripMorphology(parameter.Type);
          directSyntax = !TypeAliasMap.count(sourceType) &&
                         sourceType == actualShape->Decl->Name;
          break;
        }
      } else if (sourceInfo->ASTPtr) {
        auto *node = static_cast<ASTNode *>(sourceInfo->ASTPtr);
        if (auto *variable = dynamic_cast<VariableDecl *>(node)) {
          const std::string sourceType =
              Type::stripMorphology(variable->TypeName);
          if (variable->DeclaredTypeSyntax) {
            directSyntax = !TypeAliasMap.count(sourceType) &&
                           sourceType == actualShape->Decl->Name;
          } else if (auto *constructor =
                         dynamic_cast<CallExpr *>(variable->Init.get())) {
            const std::string sourceType =
                Type::stripMorphology(constructor->OriginalCallee);
            if (sourceType.find("::") != std::string::npos) {
              exclusion = D4ProbeExclusionReason::VariantOrRefinedNominal;
            } else {
              directSyntax =
                  constructor->ResolvedShape == actualShape->Decl &&
                  constructor->OriginalCallee == constructor->Callee &&
                  !TypeAliasMap.count(sourceType) &&
                  sourceType == actualShape->Decl->Name;
            }
          } else if (auto *constructor =
                         dynamic_cast<InitStructExpr *>(variable->Init.get())) {
            const std::string sourceType =
                Type::stripMorphology(constructor->OriginalShapeName);
            if (sourceType.find("::") != std::string::npos) {
              exclusion = D4ProbeExclusionReason::VariantOrRefinedNominal;
            } else {
              directSyntax = !TypeAliasMap.count(sourceType) &&
                             sourceType == constructor->ShapeName &&
                             sourceType == actualShape->Decl->Name;
            }
          }
        }
      }
      if (!exclusion && !directSyntax)
        exclusion = D4ProbeExclusionReason::PrimitiveOrAlias;
    }

    std::vector<D4NominalCandidateInput> pureCandidates;
    std::map<DeclarationId, FunctionDecl *> candidateMapping;
    std::vector<D4FrozenMappingEntry> frozenMapping;
    auto declarationIdentity =
        [&](FunctionDecl *function) -> std::optional<DeclarationId> {
      if (!function || !function->Loc.isValid())
        return std::nullopt;
      auto location = makeD3SourceLocation(function->Loc);
      auto identity = SemanticIdentityBuilder::declaration(
          location.File, std::to_string(location.Line) + ":" +
                             std::to_string(location.Column) + ":" +
                             function->Name);
      if (!identity)
        return std::nullopt;
      return identity.value();
    };

    if (!exclusion) {
      for (size_t ordinal = 0; ordinal < it->second.size(); ++ordinal) {
        FunctionDecl *candidate = it->second[ordinal];
        if (!candidate) {
          exclusion = D4ProbeExclusionReason::SourceHiddenOrIncomplete;
          break;
        }
        const auto candidateLocation = makeD3SourceLocation(candidate->Loc);
        if (candidateLocation.File.size() >= 4 &&
            candidateLocation.File.compare(candidateLocation.File.size() - 4,
                                           4, ".tki") == 0) {
          exclusion = D4ProbeExclusionReason::SourceHiddenOrIncomplete;
          break;
        }
        if (!candidate->Body) {
          exclusion = D4ProbeExclusionReason::NonSourceBacked;
          break;
        }
        if (!candidate->GenericParams.empty()) {
          exclusion = D4ProbeExclusionReason::GenericOrContextual;
          break;
        }
        if (candidate->Args.size() != 1 || candidate->IsVariadic ||
            candidate->Args[0].DefaultValue) {
          exclusion = D4ProbeExclusionReason::ArityOrDefault;
          break;
        }
        const auto &formal = candidate->Args[0];
        if (formal.HadRejectedTypeSideMorphology || formal.IsValueMutable ||
            formal.IsValueNullable || formal.IsValueBlocked) {
          exclusion = D4ProbeExclusionReason::AttributesOrConversion;
          break;
        }
        if (formal.IsCeded || formal.IsInit || formal.IsRawPointer ||
            formal.IsUnique || formal.IsShared || formal.IsReference ||
            formal.IsRebindable || formal.IsPointerNullable ||
            formal.IsRebindBlocked ||
            formal.IsMorphicExempt) {
          exclusion = D4ProbeExclusionReason::HandleOrPermission;
          break;
        }
        if (candidate->Effect != EffectKind::None ||
            candidate->ResolvedOutcomeTransition ||
            !candidate->LifeDependencies.empty() ||
            !candidate->MemberDependencies.empty()) {
          exclusion = D4ProbeExclusionReason::ContractUnsupported;
          break;
        }
        if (formal.Type.find("::") != std::string::npos) {
          exclusion = D4ProbeExclusionReason::VariantOrRefinedNominal;
          break;
        }
        const std::string formalSoul =
            formal.ResolvedType
                ? Type::stripMorphology(formal.ResolvedType->getSoulName())
                : "";
        if (formalSoul == "str" || formalSoul == "bytes" ||
            formalSoul.rfind("__Toka_Anon_Rec_", 0) == 0) {
          exclusion = D4ProbeExclusionReason::NonDirectNominalFormal;
          break;
        }
        if (formal.ResolvedType && (formal.ResolvedType->isBoolean() ||
                                    formal.ResolvedType->isInteger() ||
                                    formal.ResolvedType->isFloatingPoint())) {
          exclusion = D4ProbeExclusionReason::PrimitiveOrAlias;
          break;
        }
        auto formalShape =
            std::dynamic_pointer_cast<ShapeType>(formal.ResolvedType);
        if (formalShape && !formalShape->VariantSuffix.empty()) {
          exclusion = D4ProbeExclusionReason::VariantOrRefinedNominal;
          break;
        }
        if (!formalShape || !formalShape->Decl ||
            !formalShape->Decl->NominalId ||
            !formalShape->GenericArgs.empty() ||
            !formalShape->Decl->GenericParams.empty() ||
            formalShape->Decl->InstantiationTemplate) {
          exclusion = D4ProbeExclusionReason::NonDirectNominalFormal;
          break;
        }
        if (formalShape->IsWritable || formalShape->IsNullable ||
            formalShape->IsBlocked || formalShape->IsCede) {
          exclusion = D4ProbeExclusionReason::AttributesOrConversion;
          break;
        }
        const std::string formalSourceType = Type::stripMorphology(formal.Type);
        if (TypeAliasMap.count(formalSourceType) ||
            formalSourceType != formalShape->Decl->Name) {
          exclusion = D4ProbeExclusionReason::PrimitiveOrAlias;
          break;
        }
        auto declaration = declarationIdentity(candidate);
        if (!declaration || candidateMapping.count(*declaration)) {
          return infrastructureFailure(
              D4ProbeInfrastructureError::DuplicateCandidateIdentity,
              "internal D.4a candidate identity failure");
        }
        candidateMapping[*declaration] = candidate;
        frozenMapping.push_back(
            {*declaration, static_cast<unsigned>(ordinal), candidate});
        pureCandidates.emplace_back(*declaration,
                                    static_cast<unsigned>(ordinal),
                                    *formalShape->Decl->NominalId);
      }
    }

    if (exclusion) {
      auditExclusion(*exclusion);
      return runLegacyProbe().first;
    }

    auto fallbackIdentity = declarationIdentity(Fallback);
    const auto injectedError =
        m_D4ProbeAuditSession
            ? m_D4ProbeAuditSession->injectedInfrastructureError()
            : std::nullopt;
    if (injectedError && pureCandidates.size() >= 2) {
      switch (*injectedError) {
      case D4ProbeInfrastructureError::DuplicateCandidateIdentity:
        frozenMapping[1].Declaration = frozenMapping[0].Declaration;
        break;
      case D4ProbeInfrastructureError::DuplicateLegacyOrdinal:
        frozenMapping[1].LegacyOrdinal = frozenMapping[0].LegacyOrdinal;
        break;
      case D4ProbeInfrastructureError::NonContiguousLegacyOrdinal:
        frozenMapping[1].LegacyOrdinal =
            static_cast<unsigned>(frozenMapping.size());
        break;
      case D4ProbeInfrastructureError::MalformedBatch:
        fallbackIdentity = DeclarationId{};
        break;
      case D4ProbeInfrastructureError::InvalidCallSiteIdentity:
      case D4ProbeInfrastructureError::InvalidNominalShapeId:
        break;
      }
    }
    auto mappingError =
        validateD4FrozenMapping(frozenMapping, fallbackIdentity, Fallback);
    if (mappingError) {
      return infrastructureFailure(*mappingError,
                                   "internal D.4a fallback mapping failure");
    }

    auto callLocation = makeD3SourceLocation(Call->Loc);
    auto callIdentity = SemanticIdentityBuilder::semanticNode(
        callLocation.File, std::to_string(callLocation.Line) + ":" +
                               std::to_string(callLocation.Column) + ":" +
                               Name);
    if (!callIdentity) {
      return infrastructureFailure(
          D4ProbeInfrastructureError::InvalidCallSiteIdentity,
          "internal D.4a call identity failure");
    }

    SemanticNodeId pureCallIdentity = callIdentity.value();
    std::optional<NominalShapeId> pureActualNominal =
        *actualShape->Decl->NominalId;
    if (injectedError == D4ProbeInfrastructureError::InvalidCallSiteIdentity)
      pureCallIdentity = SemanticNodeId{};
    else if (injectedError ==
             D4ProbeInfrastructureError::InvalidNominalShapeId)
      pureActualNominal.reset();
    auto pure = PureNominalOverloadProbe::run(
        D4PureNominalProbeInput(pureCallIdentity, pureActualNominal,
                                std::move(pureCandidates)),
        m_D4ProbeAuditSession && m_D4ProbeAuditSession->reverseSchedule()
            ? D4ProbeSchedule::ReverseForTesting
            : D4ProbeSchedule::LegacyOrder);
    if (!pure) {
      return infrastructureFailure(
          *pure.Error, std::string("internal D.4a pure probe failure: ") +
                           toString(*pure.Error));
    }

    D4ProbeAuditRecord auditRecord = makeAuditRecord();
    auditRecord.Location = {callLocation.File, callLocation.Line,
                            callLocation.Column};
    auditRecord.Callee = Name;
    auditRecord.Disposition = pure.Result->disposition();
    auditRecord.LegacyReason = pure.Result->legacyReason();
    for (size_t index = 0; index < pure.Result->candidates().size(); ++index) {
      const auto &result = pure.Result->candidates()[index];
      auditRecord.Candidates.push_back(
          {result.Declaration.canonicalKey(), result.LegacyOrdinal,
           it->second[index]->Args[0].ResolvedType
               ? std::dynamic_pointer_cast<ShapeType>(
                     it->second[index]->Args[0].ResolvedType)
                     ->Decl->NominalId->canonical()
               : "",
           result.Compatible});
    }
    FunctionDecl *pureSelected = nullptr;
    if (pure.Result->selectedDeclaration()) {
      auto mapped = candidateMapping.find(*pure.Result->selectedDeclaration());
      if (mapped == candidateMapping.end()) {
        return infrastructureFailure(
            D4ProbeInfrastructureError::MalformedBatch,
            "internal D.4a selected declaration mapping failure");
      }
      pureSelected = mapped->second;
      auditRecord.SelectedDeclarationIdentity =
          pure.Result->selectedDeclaration()->canonicalKey();
    }

    const bool forceLegacy =
        m_D4ProbeAuditSession && m_D4ProbeAuditSession->forceLegacy();
    size_t auditIndex = 0;
    if (m_D4ProbeAuditSession)
      auditIndex = m_D4ProbeAuditSession->append(std::move(auditRecord), Call);

    if (pure.Result->disposition() == D4ProbeDisposition::UniqueCompatible &&
        !forceLegacy)
      return pureSelected;

    auto legacy = runLegacyProbe();
    if (m_D4ProbeAuditSession) {
      auto legacyIdentity = declarationIdentity(legacy.first);
      m_D4ProbeAuditSession->setForcedLegacySelection(
          auditIndex,
          legacyIdentity
              ? std::optional<std::string>(legacyIdentity->canonicalKey())
              : std::nullopt,
          legacy.second);
    }
    return legacy.first;
  };

  auto lexicalModuleForCall = [&]() -> ModuleScope * {
    SourceLocation loc = Call->Loc;
    if (!loc.isValid() && CurrentFunction)
      loc = CurrentFunction->Loc;
    return getLexicalModule(loc);
  };

  // [NEW] Generic Constructor Pre-Check
  // If CallName looks like a generic type "Box<i32>", try to resolve it
  // as a Type. This triggers monomorphization in resolveType.
  if (CallName.find('<') != std::string::npos) {
    std::string genericBase = CallName.substr(0, CallName.find('<'));
    auto possibleType = toka::Type::fromString(CallName);
    if (isTypeNameVisible(genericBase, getLoc(Call)) && possibleType &&
        !possibleType->isUnknown()) {
      auto resolved = resolveType(possibleType);
      if (auto shapeT = std::dynamic_pointer_cast<toka::ShapeType>(resolved)) {
        if (shapeT->Decl) {
          Sh = shapeT->Decl;
          Call->Callee = shapeT->Name; // Update Call Name to Mangled
                                       // Name for CodeGen!
          CallName = shapeT->Name;     // Update local var for verification
                                       // logic below

          // [Legacy] Bare union constructor: check member name if provided
          if (Sh->Kind == ShapeKind::Union) {
            if (Call->Args.size() == 1) {
              // Check if the argument is a named argument
              // Actually the Parser produces named args as BinaryExpr
              // with
              // "="? Wait, Toka syntax for named args is `Func(name =
              // val)`. In CallExpr::Args, this is parsed as
              // BinaryExpr("=", Var(name), Val). But checkCallExpr
              // usually iterates args and checks them. We need to peek
              // at the arg structure.

              // Moved logic to "4. Regular Function Lookup" section
              // below because Sh might be found there too.
            }
          }
        }
      }
    }
  }

  size_t scopePos = CallName.find("::");
  if (!Sh && scopePos != std::string::npos) {
    std::string ModName = CallName.substr(0, scopePos);
    std::string FuncName = CallName.substr(scopePos + 2);
    SymbolInfo *modSpecPtr = nullptr;
    std::string actualModName = ModName;
    if (CurrentScope->findVariableWithDeref(ModName, modSpecPtr, actualModName)) {
      SymbolInfo modSpec = *modSpecPtr;
      modSpecPtr->HasBeenUsed = true;
      if (modSpecPtr->ImportingDecl) {
        const_cast<ImportDecl*>(modSpecPtr->ImportingDecl)->HasBeenUsed = true;
      }
      if (modSpec.ReferencedModule) {
        ModuleScope *target = (ModuleScope *)modSpec.ReferencedModule;
        if (target->Functions.count(FuncName)) {
          Fn = pickModuleFunction(target, FuncName, target->Functions[FuncName]);
          if (d4InfrastructureFailed)
            return toka::Type::fromString("unknown");
          if (Fn && (getActiveEncapEpoch() == "0.19" || Fn->isPkg()) &&
              !isDeclAccessible(Fn, Fn->Vis, Call->Loc)) {
            error(Call, DiagID::ERR_GENERIC_SEMA,
                  "Function '" + FuncName +
                      "' is not visible from module '" + ModName + "'");
            return toka::Type::fromString("unknown");
          }
        } else if (target->Externs.count(FuncName))
          Ext = target->Externs[FuncName];
        else if (target->Shapes.count(FuncName))
          Sh = target->Shapes[FuncName];

        if (!Fn && !Ext && !Sh) {
          // No debug prints
        }
      } else {
        error(Call, DiagID::ERR_SEMA_MODULE_NOT_FOUND_OR_NOT_IMPORTED, ModName);
        return toka::Type::fromString("unknown");
      }
    } else {
      error(Call, DiagID::ERR_SEMA_MODULE_NOT_FOUND_OR_NOT_IMPORTED, ModName);
      return toka::Type::fromString("unknown");
    }
  } else if (!Sh) {
    SymbolInfo *visibleSymbol = nullptr;
    std::string visibleName = CallName;
    bool hasVisibleSymbol = CurrentScope->findVariableWithDeref(
        CallName, visibleSymbol, visibleName);

    if (hasVisibleSymbol && visibleSymbol->TypeObj &&
        visibleSymbol->TypeObj->toString() == "extern" &&
        ExternMap.count(CallName))
      Ext = ExternMap[CallName];
    else if (isTypeNameVisible(CallName, getLoc(Call)))
      Sh = findVisibleShapeDecl(CallName, getLoc(Call));

    // Fallback: Check if it's a type alias to a shape
    if (!Fn && !Ext && !Sh && isTypeNameVisible(CallName, getLoc(Call)) &&
        TypeAliasMap.count(CallName)) {
      std::string target = TypeAliasMap[CallName].Target;
      // [FIX] Generic Alias Resolution: Resolve the type string first
      // This handles 'alias Node = GenericNode<i32>' by triggering
      // instantiation and returning the mangled ShapeType.
      auto potentialType = toka::Type::fromString(target);
      if (potentialType && !potentialType->isUnknown()) {
        auto resolved = resolveType(potentialType);
        if (auto shapeT =
                std::dynamic_pointer_cast<toka::ShapeType>(resolved)) {
          if (shapeT->Decl) {
            Sh = shapeT->Decl;
            // Update Callee to the concrete mangled name (e.g.
            // Generic_M_i32) This ensures CodeGen calls the correct
            // function.
            Call->Callee = shapeT->Name;
          }
        }
      }

      // Legacy/Simple Fallback (if resolveType didn't yield a ShapeDecl
      // logic above covers most)
      if (!Sh && ShapeMap.count(target)) {
        Sh = ShapeMap[target];
        // If simple alias, we might also want to update Callee?
        // Typically code expects Callee to be the Shape Name.
        // For 'alias P = Point', target='Point'.
        Call->Callee = target;
      }
    }
  }
  // Local Scope Lookup (Local, Imported, or Shadowed)
  SymbolInfo sym;
  SymbolInfo *symPtr = nullptr;
  bool hasLexicalValue = false;
  std::string actualCallName = CallName;
  if (CurrentScope->findVariableWithDeref(CallName, symPtr, actualCallName)) {
    sym = *symPtr;
    hasLexicalValue = scopePos == std::string::npos && !sym.IsTypeAlias &&
                      (sym.IsDeclaredVariable || sym.IsFunctionParameter);
    if (hasLexicalValue) {
      Fn = nullptr;
      Ext = nullptr;
      Sh = nullptr;
    }
    // A callable invocation is still a use of its binding.  It must observe
    // the same cede invalidation state as a field read or ordinary variable
    // expression; otherwise a transferred callback could be invoked again.
    if (hasPlaceState(symPtr->placeFact(), PlaceState::Moved)) {
      error(Call, DiagID::ERR_USE_MOVED, actualCallName);
      recordDecision(Call, SemanticRuleID::OwnMove001,
                     SemanticOperation::OwnershipTransfer,
                     SemanticDecision::Reject, SemanticReason::AlreadyMoved,
                     Type::stripMorphology(actualCallName),
                     Type::stripMorphology(actualCallName), symPtr->MoveLoc);
      if (symPtr->MoveLoc.isValid())
        DiagnosticEngine::report(symPtr->MoveLoc, DiagID::NOTE_GENERIC,
                                 "value moved here");
      return toka::Type::fromString("unknown");
    }
    symPtr->HasBeenUsed = true;
    if (symPtr->ImportingDecl) {
      const_cast<ImportDecl*>(symPtr->ImportingDecl)->HasBeenUsed = true;
    }
    if (sym.TypeObj && sym.TypeObj->toString() == "fn" && sym.ASTPtr) {
      auto *symFn = static_cast<FunctionDecl *>(sym.ASTPtr);
      Fn = pickModuleFunction((ModuleScope *)sym.ReferencedModule, symFn->Name,
                              symFn);
      if (d4InfrastructureFailed)
        return toka::Type::fromString("unknown");
    } else if (sym.TypeObj && sym.TypeObj->toString() == "extern" &&
               sym.ASTPtr) {
      Ext = static_cast<ExternDecl *>(sym.ASTPtr);
    }

    if (!Fn && !Ext && !Sh && sym.TypeObj &&
        (sym.TypeObj->isFunction() || sym.TypeObj->isDynFn()))
      indirectCallRollback.emplace(*this, Call->Args, true, false, false);

    // Formal callable invocation. Closures and user-defined callable values
    // share the same receiver-permission path.
    if (!Fn && !Ext && !Sh && sym.TypeObj) {
      if (auto sTy = std::dynamic_pointer_cast<ShapeType>(sym.TypeObj)) {
        std::string shapeName =
            sTy->Decl ? (sTy->Decl->CodegenName.empty()
                             ? sTy->Decl->Name
                             : sTy->Decl->CodegenName)
                      : sTy->getSoulName();
        bool hasCall = MethodDecls.count(shapeName) &&
                       MethodDecls[shapeName].count("call");
        bool isCallable = ImplMap.count(shapeName + "@Callable") != 0;
        if (hasCall && !isCallable) {
          error(Call, DiagID::ERR_SEMA_CALLABLE_PROTOCOL_REQUIRED, shapeName);
          return toka::Type::fromString("unknown");
        } else if (hasCall && isCallable) {
          FunctionDecl *invokeFn = MethodDecls[shapeName]["call"];
          std::unique_ptr<Expr> stage0CallableReceiverExpression;
          std::optional<ExplicitCedePreparedFacts>
              stage0CallableReceiverFacts;
          if (SemanticEvidence::isCallTransferShadowEnabled() &&
              stage0CallEntrySnapshot) {
            auto callableBinding = std::make_unique<VariableExpr>(CallName);
            callableBinding->Loc = Call->Loc;
            callableBinding->ResolvedType = sym.TypeObj;
            if (Call->CallableReceiver == CallableReceiverMode::Consuming) {
              stage0CallableReceiverExpression =
                  std::make_unique<CedeExpr>(std::move(callableBinding));
            } else {
              stage0CallableReceiverExpression = std::move(callableBinding);
            }
            stage0CallableReceiverExpression->Loc = Call->Loc;
            stage0CallableReceiverExpression->ResolvedType = sym.TypeObj;
            auto receiverLegacy = buildShadowCallTransferPlan(
                Call, stage0CallableReceiverExpression.get(), sym.TypeObj,
                nullptr, false, false, false, false, false,
                CallTransferRoute::Callable, false,
                CallExecutionBoundary::None, 0, 1);
            stage0CallableReceiverFacts = buildExplicitCedeStage0ActualFacts(
                stage0CallableReceiverExpression.get(), sym.TypeObj,
                receiverLegacy, &stage0CallEntrySnapshot->State,
                stage0CallEntrySnapshot->Revision);
          }
          if (Call->ResolvedFn == invokeFn &&
              Call->Args.size() == invokeFn->Args.size()) {
            return invokeFn->ResolvedReturnType
                       ? invokeFn->ResolvedReturnType
                       : toka::Type::fromString(MethodMap[shapeName]["call"]);
          }
          CallableReceiverMode required = invokeFn->ClosureReceiver;
          if (!invokeFn->IsClosureInvoke && !invokeFn->Args.empty()) {
            if (invokeFn->Args[0].IsCeded)
              required = CallableReceiverMode::Consuming;
            else if (invokeFn->Args[0].IsValueMutable)
              required = CallableReceiverMode::Mutable;
          }

          if (required == CallableReceiverMode::Consuming &&
              Call->CallableReceiver != CallableReceiverMode::Consuming) {
            error(Call, DiagID::ERR_SEMA_CALLABLE_CONSUME_REQUIRED, CallName,
                  CallName);
          } else if (required == CallableReceiverMode::Mutable &&
                     Call->CallableReceiver == CallableReceiverMode::Shared) {
            error(Call, DiagID::ERR_SEMA_CALLABLE_MUTABLE_REQUIRED, CallName,
                  CallName);
          }
          if (required != CallableReceiverMode::Consuming &&
              Call->CallableReceiver == CallableReceiverMode::Consuming) {
            Call->CallableReceiver = required;
          }
          if (required == CallableReceiverMode::Mutable && symPtr &&
              !symPtr->IsDeclaredMutable) {
            error(Call, DiagID::ERR_SEMA_CALLABLE_NOT_WRITABLE, CallName);
          }
          if (required == CallableReceiverMode::Mutable && symPtr) {
            // An exclusive callable invocation may mutate its captured
            // payload.  It consumes mutable capability just like a writable
            // argument or receiver call for warning purposes.
            symPtr->HasBeenMutated = true;
          }

          AccessPath callablePath =
              canonicalizeAccessPath(makeAccessPath(CallName));
          std::optional<PALConflict> conflict;
          if (required == CallableReceiverMode::Consuming)
            conflict = PALCheckerState.verifyInvalidation(callablePath);
          else if (required == CallableReceiverMode::Mutable)
            conflict = PALCheckerState.verifyExclusiveMutation(callablePath);
          else
            conflict = PALCheckerState.verifyAccess(callablePath);
          if (conflict) {
            error(Call, required == CallableReceiverMode::Consuming
                            ? DiagID::ERR_MOVE_BORROWED
                            : DiagID::ERR_BORROW_MUT,
                  conflict->displayPath());
          }

          bool signatureDrivenCallableSlice = false;
          const size_t callableArgumentCount =
              invokeFn->Args.empty() ? 0 : invokeFn->Args.size() - 1;
          bool callableFormalsEligible = callableArgumentCount > 0;
          for (size_t index = 1; index < invokeFn->Args.size(); ++index) {
            const auto &formal = invokeFn->Args[index];
            if (formal.DefaultValue || formal.IsInit || formal.IsRebindable ||
                formal.IsValueMutable) {
              callableFormalsEligible = false;
              break;
            }
          }
          if (m_EnableSignatureDrivenCallCede &&
              required == CallableReceiverMode::Shared &&
              !invokeFn->IsClosureInvoke &&
              Call->Args.size() == callableArgumentCount &&
              !invokeFn->IsVariadic &&
              (invokeFn->Effect == EffectKind::None ||
               invokeFn->Effect == EffectKind::Async) &&
              !invokeFn->ResolvedOutcomeTransition &&
              invokeFn->LifeDependencies.empty() &&
              invokeFn->MemberDependencies.empty() &&
              !invokeFn->Args[0].IsCeded &&
              !invokeFn->Args[0].IsValueMutable &&
              callableFormalsEligible &&
              !m_IsPrecomputingCaptures && m_D3SpeculativeCallDepth == 0 &&
              CurrentModule && !CurrentModule->IsInterface)
            signatureDrivenCallableSlice = true;
          struct PendingCallableCede {
            size_t Index = 0;
            std::shared_ptr<Type> ArgumentType;
            std::shared_ptr<Type> FormalType;
          };
          std::vector<PendingCallableCede> pendingCallableCedes;
          std::vector<bool> plannedCallableCede(Call->Args.size(), false);
          std::vector<std::pair<AccessPath, size_t>> callableArgumentPaths;
          const size_t callableDiagnosticStart =
              DiagnosticEngine::records().size();
          CallArgumentRollbackGuard callableRollback(*this, Call->Args);
          std::vector<bool> callableFormals(Call->Args.size(), false);
          std::vector<std::string> callableNames(Call->Args.size());
          for (size_t index = 0; index < Call->Args.size() &&
                                 index + 1 < invokeFn->Args.size();
               ++index) {
            callableFormals[index] = invokeFn->Args[index + 1].IsCeded;
            callableNames[index] = invokeFn->Args[index + 1].Name;
          }
          if (SemanticEvidence::isCallTransferShadowEnabled() &&
              stage0CallEntrySnapshot) {
            Stage0CallTransactionItemInput receiverInput;
            receiverInput.Argument = stage0CallableReceiverExpression.get();
            receiverInput.ArgumentType = sym.TypeObj;
            receiverInput.PreparedActual = stage0CallableReceiverFacts;
            receiverInput.FormalType = invokeFn->Args[0].ResolvedType
                                           ? invokeFn->Args[0].ResolvedType
                                           : resolveType(
                                                 Sema::synthesizePhysicalTypeObject(
                                                     invokeFn->Args[0]),
                                                 false);
            receiverInput.FormalIsCeded = invokeFn->Args[0].IsCeded;
            receiverInput.FormalDeclaration =
                buildStage0FormalDeclarationFacts(&invokeFn->Args[0]);
            receiverInput.FormalIndex = 1;
            std::vector<Stage0CallTransactionItemInput> transactionArguments;
            for (size_t index = 0; index < Call->Args.size() &&
                                   index + 1 < invokeFn->Args.size();
                 ++index) {
              Stage0CallTransactionItemInput input;
              input.Argument = Call->Args[index].get();
              input.FormalType = invokeFn->Args[index + 1].ResolvedType
                                     ? invokeFn->Args[index + 1].ResolvedType
                                     : resolveType(
                                           Sema::synthesizePhysicalTypeObject(
                                               invokeFn->Args[index + 1]),
                                           false);
              input.FormalIsCeded = invokeFn->Args[index + 1].IsCeded;
              input.FormalIsInit = invokeFn->Args[index + 1].IsInit;
              input.ActualIsInit = Call->isInitArgument(index);
              input.FormalDeclaration = buildStage0FormalDeclarationFacts(
                  &invokeFn->Args[index + 1]);
              input.ArgumentIndex = static_cast<unsigned>(index + 1);
              input.FormalIndex = static_cast<unsigned>(index + 2);
              transactionArguments.push_back(std::move(input));
            }
            recordExplicitCedeStage0Transaction(
                Call, CallName, CallTransferRoute::Callable,
                std::move(receiverInput), std::move(transactionArguments),
                &*stage0CallEntrySnapshot,
                static_cast<unsigned>(callableArgumentCount),
                static_cast<unsigned>(Call->Args.size()),
                !invokeFn->IsVariadic &&
                    Call->Args.size() == callableArgumentCount);
          }
          if (!preflightExplicitCallCedeAliases(
                  Call->Args, callableFormals, callableNames)) {
            markExplicitCedeStage0RouteValidationComplete(Call);
            return toka::Type::fromString("unknown");
          }
          
          if (Call->Args.size() != invokeFn->Args.size() - 1) {
             error(Call, DiagID::ERR_SEMA_CLOSURE_EXPECTS_ARGUMENTS_BUT_GOT, std::to_string(invokeFn->Args.size() - 1), std::to_string(Call->Args.size()));
          } else {
             for (size_t i = 0; i < Call->Args.size(); ++i) {
                Call->Args[i] = foldGenericConstant(std::move(Call->Args[i]));
                auto expectedTy = invokeFn->Args[i + 1].ResolvedType
                                      ? invokeFn->Args[i + 1].ResolvedType
                                      : resolveType(
                                            Sema::synthesizePhysicalTypeObject(
                                                invokeFn->Args[i + 1]));
                bool oldAllowPermissionSuffix = m_AllowPermissionSuffix;
                m_AllowPermissionSuffix =
                    hasExplicitCallArgumentWriteSigil(Call->Args[i].get());
                auto argTy = checkArgumentWithHandleCapture(
                    Call->Args[i].get(), expectedTy,
                    invokeFn->Args[i + 1].IsUnique,
                    invokeFn->Args[i + 1].IsCeded);
                m_AllowPermissionSuffix = oldAllowPermissionSuffix;
                const auto &param = invokeFn->Args[i + 1];
                if (signatureDrivenCallableSlice && param.IsCeded) {
                  if (Call->Args.size() == 1) {
                    elaborateSignatureDrivenCedeArgument(
                        Call->Args[i], argTy, expectedTy);
                  } else if (elaborateSignatureDrivenCedeArgument(
                                 Call->Args[i], argTy, expectedTy, false)) {
                    plannedCallableCede[i] = true;
                    pendingCallableCedes.push_back({i, argTy, expectedTy});
                  }
                }
                AccessPath callableArgPath =
                    canonicalizeAccessPath(makeAccessPath(Call->Args[i].get()));
                if (callableArgPath)
                  callableArgumentPaths.push_back({callableArgPath, i});
                checkCedeArgument(
                    i, Call->Args[i].get(), param, argTy, expectedTy,
                    static_cast<unsigned>(i + 2), CallTransferRoute::Callable,
                    invokeFn->Effect == EffectKind::Async,
                    i < plannedCallableCede.size() && plannedCallableCede[i]);
                if (invokeFn->Effect == EffectKind::Async) {
                  checkStartBoundaryArgument(
                      Call->Args[i].get(), argTy, param.IsCeded,
                      dynamic_cast<CedeExpr *>(Call->Args[i].get()) != nullptr ||
                          (i < plannedCallableCede.size() &&
                           plannedCallableCede[i]),
                      param.Name, param.Loc);
                }
                AccessCapability declaredCapability =
                    getAccessCapability(Call->Args[i].get(), true);
                AccessCapability argCapability =
                    getAccessCapability(Call->Args[i].get());
                AccessIntent argIntent = getAccessIntent(Call->Args[i].get());
                const bool paramIsHatted =
                    param.IsRawPointer || param.IsUnique || param.IsShared ||
                    param.IsReference;
                const bool lacksHandleCapability =
                    paramIsHatted && param.IsRebindable &&
                    (!declaredCapability.HandleRebindable ||
                     !argCapability.HandleRebindable ||
                     !argIntent.HandleRebind);
                const bool lacksPayloadCapability =
                    param.IsValueMutable &&
                    !isIndependentCedeTransfer(Call->Args[i].get(), param) &&
                    (!declaredCapability.PayloadWritable ||
                     !argCapability.PayloadWritable ||
                     !argIntent.PayloadWrite);
                if (lacksHandleCapability || lacksPayloadCapability) {
                    error(Call->Args[i].get(),
                          DiagID::ERR_SEMA_TYPE_MISMATCH_FOR_ARGUMENT_EXPECTED_GOT,
                          std::to_string(i + 1), expectedTy->getSoulName(),
                          argTy->getSoulName());
                }
                validateCallArgumentMutSigil(Call->Args[i].get(),
                                             param.IsValueMutable, param.Name,
                                             param.Loc, Call->Loc, i);
                std::string expectedBase = Type::stripMorphology(invokeFn->Args[i + 1].Type);
                std::string actualBase = argTy->getSoulName();
                if (expectedBase != actualBase && expectedBase != "unknown" && actualBase != "unknown") {
                    if (!isTypeCompatible(toka::Type::fromString(resolveType(actualBase)), toka::Type::fromString(resolveType(expectedBase)))) {
                        DiagnosticEngine::report(getLoc(Call->Args[i].get()), DiagID::ERR_TYPE_MISMATCH,
                                                 "Argument " + std::to_string(i + 1), expectedBase, actualBase);
                        HasError = true;
                    }
                }
             }
          }
          for (size_t left = 0; left < callableArgumentPaths.size(); ++left) {
            for (size_t right = left + 1; right < callableArgumentPaths.size();
                 ++right) {
              const auto &[leftPath, leftIndex] = callableArgumentPaths[left];
              const auto &[rightPath, rightIndex] = callableArgumentPaths[right];
              if (!PALCheckerState.pathsOverlap(leftPath, rightPath) ||
                  (!plannedCallableCede[leftIndex] &&
                   !plannedCallableCede[rightIndex]))
                continue;
              error(Call->Args[rightIndex].get(),
                    DiagID::ERR_CALL_ARGUMENT_ALIAS_CONFLICT,
                    rightPath.toLegacyString(), leftPath.toLegacyString());
            }
          }
          for (const auto &pending : pendingCallableCedes) {
            AccessPath path = canonicalizeAccessPath(
                makeAccessPath(Call->Args[pending.Index].get()));
            if (path) {
              if (auto conflict = PALCheckerState.verifyInvalidation(path))
                error(Call->Args[pending.Index].get(),
                      DiagID::ERR_MOVE_BORROWED,
                      conflict->displayPath());
            }
          }
          if (!pendingCallableCedes.empty()) {
            const auto &records = DiagnosticEngine::records();
            const bool callableHasError =
                std::any_of(records.begin() +
                                std::min(callableDiagnosticStart, records.size()),
                            records.end(), [](const auto &record) {
                              return record.Level == DiagLevel::Error;
                            });
            if (!callableHasError) {
              for (const auto &pending : pendingCallableCedes)
                elaborateSignatureDrivenCedeArgument(
                    Call->Args[pending.Index], pending.ArgumentType,
                    pending.FormalType);
            }
          }
          if (!m_IsPrecomputingCaptures) {
            Call->ResolvedFn = invokeFn;

            auto varE = std::make_unique<VariableExpr>(CallName);
            varE->IsValueMutable =
                required == CallableReceiverMode::Mutable;
            varE->ResolvedType = sym.TypeObj;
            Call->Args.insert(Call->Args.begin(), std::move(varE));
          }

          if (required == CallableReceiverMode::Consuming) {
            CurrentScope->markMoved(CallName, Call->Loc);
          }
          if (symPtr && !invokeFn->LifeDependencies.empty()) {
            for (const auto &dep : invokeFn->LifeDependencies) {
              if (Type::stripMorphology(dep) == "self") {
                m_LastLifeDependencies.insert(symPtr->LifeDependencySet.begin(),
                                              symPtr->LifeDependencySet.end());
              }
            }
          }

          auto callableReturn =
              invokeFn->ResolvedReturnType
                  ? invokeFn->ResolvedReturnType
                  : toka::Type::fromString(MethodMap[shapeName]["call"]);
          if (invokeFn->Effect == EffectKind::Async) {
            markExplicitCedeStage0RouteValidationComplete(Call);
            return resolveType(std::make_shared<ShapeType>(
                "TaskHandle",
                std::vector<std::shared_ptr<toka::Type>>{callableReturn}));
          }
          markExplicitCedeStage0RouteValidationComplete(Call);
          return callableReturn;
        }
      }

      if (sym.TypeObj->isFunction() || sym.TypeObj->isDynFn()) {
        CallableReceiverMode required = symPtr ? symPtr->CallableReceiver
                                               : getCallableReceiverMode(*sym.TypeObj);
        if (required == CallableReceiverMode::Consuming &&
            Call->CallableReceiver != CallableReceiverMode::Consuming) {
          error(Call, DiagID::ERR_SEMA_CALLABLE_CONSUME_REQUIRED, CallName,
                CallName);
        } else if (required == CallableReceiverMode::Mutable &&
                   Call->CallableReceiver == CallableReceiverMode::Shared) {
          error(Call, DiagID::ERR_SEMA_CALLABLE_MUTABLE_REQUIRED, CallName,
                CallName);
        }
        if (required == CallableReceiverMode::Mutable && symPtr &&
            !symPtr->IsDeclaredMutable) {
          error(Call, DiagID::ERR_SEMA_CALLABLE_NOT_WRITABLE, CallName);
        }
        if (required == CallableReceiverMode::Mutable && symPtr) {
          // See the formal-callable path above: an exclusive invocation is a
          // mutable use even if the closure body is opaque at this call site.
          symPtr->HasBeenMutated = true;
        }
        if (required != CallableReceiverMode::Consuming &&
            Call->CallableReceiver == CallableReceiverMode::Consuming)
          Call->CallableReceiver = required;
        if (required == CallableReceiverMode::Consuming) {
          // A consuming invoke cannot manufacture ownership of an ordinary
          // borrowed formal, including one instantiated from generic F.
          // The receiver contract and the parameter's cede contract are
          // independent; reject before changing the source's place state.
          if (symPtr && symPtr->IsFunctionParameter && !symPtr->IsCeded)
            error(Call, DiagID::ERR_SEMA_CANNOT_CEDE_NON_CEDE_PARAMETER, CallName);
          else
            CurrentScope->markMoved(CallName, Call->Loc);
        }
      }
    }
  }

  // A value binding shadows declarations even when it is not callable. Never
  // replace that selection with a module or specialization-cache name match.
  // A generic body is checked at its instantiation site but retains the
  // lexical namespace of its defining module.
  if (!hasLexicalValue && !Fn && !Ext && !Sh) {
    auto findLexicalSymbol = [&](ModuleScope *lexical) {
      if (!lexical)
        return;
      auto symbol = lexical->LexicalSymbols.find(CallName);
      if (symbol != lexical->LexicalSymbols.end()) {
        SymbolInfo &lexicalInfo = symbol->second;
        if (lexicalInfo.TypeObj && lexicalInfo.TypeObj->toString() == "fn") {
          Fn = static_cast<FunctionDecl *>(lexicalInfo.ASTPtr);
        } else if (lexicalInfo.TypeObj &&
                   lexicalInfo.TypeObj->toString() == "extern") {
          Ext = static_cast<ExternDecl *>(lexicalInfo.ASTPtr);
        }
        if (Fn || Ext || Sh) {
          lexicalInfo.HasBeenUsed = true;
          if (lexicalInfo.ImportingDecl) {
            const_cast<ImportDecl *>(lexicalInfo.ImportingDecl)->HasBeenUsed =
                true;
          }
        }
      }
    };

    findLexicalSymbol(lexicalModuleForCall());
    if (!Fn && !Ext && !Sh && CurrentFunction) {
      auto owner = DeclarationLexicalScopes.find(CurrentFunction);
      if (owner != DeclarationLexicalScopes.end())
        findLexicalSymbol(owner->second);
    }
    if (!Fn && !Ext && !Sh && CurrentFunction) {
      auto context = InstantiationLexicalScopes.find(CurrentFunction);
      if (context != InstantiationLexicalScopes.end())
        findLexicalSymbol(context->second);
    }
  }

  // Concrete generic instances are compiler-created and are not source-level
  // imports. Keep this internal fallback narrow so GlobalFunctions cannot leak
  // unselected module symbols into the current namespace.
  if (!hasLexicalValue && !Fn && !Ext && !Sh) {
    auto instance = InstantiationCache.find(CallName);
    if (instance != InstantiationCache.end()) {
      const auto entry = instance->second;
      const auto validation =
          entry ? entry->Validation
                : GenericSpecializationValidationState::Unchecked;
      if (validation != GenericSpecializationValidationState::Valid) {
        const bool isInFlightAdmitted =
            validation == GenericSpecializationValidationState::InFlight &&
            entry && entry->Instance &&
            entry->Instance->NativeSyncFactory == NativeSyncFactoryKind::None &&
            entry->Instance->Effect == EffectKind::None &&
            entry->Instance->ReturnContract.Effect == EffectKind::None;
        if (!isInFlightAdmitted) {
          if (directArgumentRollback)
            directArgumentRollback->reject();
          if (!m_GenericValidationFrames.empty())
            m_GenericValidationFrames.back().HasInvalidDependency = true;
          if (!m_CallableReturnFrames.empty())
            m_CallableReturnFrames.back().Facts.Complete = false;
          if (!m_StaticReturnStorageFrames.empty())
            m_StaticReturnStorageFrames.back().Complete = false;
          if (!m_IndependentReturnFrames.empty())
            m_IndependentReturnFrames.back().Complete = false;
          if (SemanticEvidence::isCallTransferShadowEnabled() &&
              stage0CallEntrySnapshot) {
            m_Stage0InvalidGenericSpecializationCalls.insert(Call);
            rollbackInvalidSpecializationDescendants = true;
          }
          if (validation == GenericSpecializationValidationState::InFlight) {
            if (entry) {
              entry->Validation = GenericSpecializationValidationState::Invalid;
              entry->BodyQualification = GenericBodyQualificationState::Invalid;
              SemanticEvidence::rollbackGenericBodyCallQualification(
                  entry->SpecializationIdentity);
            }
            error(Call, DiagID::ERR_GENERIC_SEMA,
                  "recursive generic specialization is not supported: " + CallName);
            return toka::Type::fromString("unknown");
          }
        } else {
          if (!m_CallableReturnFrames.empty())
            m_CallableReturnFrames.back().Facts.Complete = false;
          if (!m_StaticReturnStorageFrames.empty())
            m_StaticReturnStorageFrames.back().Complete = false;
          if (!m_IndependentReturnFrames.empty())
            m_IndependentReturnFrames.back().Complete = false;
          if (!m_ActiveGenericTemplateStack.empty()) {
            for (const auto &active : m_ActiveGenericTemplateStack) {
              if (active.CacheEntry == entry ||
                  std::find(active.CycleMembers.begin(),
                            active.CycleMembers.end(),
                            entry) != active.CycleMembers.end()) {
                m_ActiveGenericTemplateStack.back().LowLink =
                    std::min(m_ActiveGenericTemplateStack.back().LowLink,
                             active.StackIndex);
                break;
              }
            }
          }
        }
      }
      if (!entry ||
          validation == GenericSpecializationValidationState::Unchecked) {
        if (entry) {
          entry->Validation = GenericSpecializationValidationState::Invalid;
          entry->BodyQualification = GenericBodyQualificationState::Invalid;
          SemanticEvidence::rollbackGenericBodyCallQualification(
              entry->SpecializationIdentity);
        }
        error(Call, DiagID::ERR_GENERIC_SEMA,
              "recursive generic specialization is not supported: " + CallName);
        return toka::Type::fromString("unknown");
      }
      if (validation == GenericSpecializationValidationState::Valid &&
          SemanticEvidence::isGenericBodyCallQualificationEnabled()) {
        std::string parentIdentity;
        if (CurrentFunction &&
            !m_Stage0GenericBodyQualificationPromotionScopes.empty()) {
          auto parent = InstantiationSemanticKeys.find(CurrentFunction);
          if (parent != InstantiationSemanticKeys.end())
            parentIdentity = parent->second;
        }
        SemanticEvidence::recordGenericBodyCallQualificationDependency(
            parentIdentity, entry->SpecializationIdentity);
        const bool promoteQualification =
            stage0CallEntrySnapshot.has_value() &&
            (m_Stage0GenericBodyQualificationPromotionScopes.empty() ||
             m_Stage0GenericBodyQualificationPromotionScopes.back());
        if (promoteQualification &&
            entry->BodyQualification == GenericBodyQualificationState::Prepared)
          promoteStage0GenericBodyQualification(entry);
        if (promoteQualification &&
            entry->BodyQualification !=
                GenericBodyQualificationState::Complete) {
          if (directArgumentRollback)
            directArgumentRollback->reject();
          m_Stage0InvalidGenericSpecializationCalls.insert(Call);
          rollbackInvalidSpecializationDescendants = true;
        }
      }
      Fn = entry->Instance;
    }
  }

  auto checkIndirectCedeArgument =
      [&](size_t argumentIndex, const std::shared_ptr<Type> &argumentType,
          const std::shared_ptr<Type> &expectedType, bool plannedImplicit,
          bool requireExplicitNamedSource) {
        if (!expectedType || !expectedType->IsCede)
          return;

        const bool callerCeded =
            dynamic_cast<CedeExpr *>(Call->Args[argumentIndex].get()) !=
                nullptr ||
            plannedImplicit;
        const bool namedStage1Source =
            requireExplicitNamedSource && !callerCeded &&
            isStage1NamedSource(Call->Args[argumentIndex].get());
        const bool exempt =
            !namedStage1Source && (canImplicitlyPassToCede(argumentType) ||
                                   canPreserveBareSignatureCede(argumentType));
        if (!callerCeded && !exempt)
          error(Call->Args[argumentIndex].get(),
                DiagID::ERR_SEMA_ARGUMENT_MUST_BE_EXPLICITLY_PASSED_WITH_2);

        const std::string subject =
            getPathString(Call->Args[argumentIndex].get());
        recordDecision(
            Call->Args[argumentIndex].get(), SemanticRuleID::OwnCede001,
            SemanticOperation::CedeObligation,
            (!callerCeded && !exempt) ? SemanticDecision::Reject
                                      : SemanticDecision::Allow,
            (!callerCeded && !exempt) ? SemanticReason::MissingExplicitCede
                                      : SemanticReason::CedeConsumed,
            subject, "arg" + std::to_string(argumentIndex + 1));
        const auto evidenceV2 = classifyCedeEvidenceV2(
            Call->Args[argumentIndex].get(), argumentType);
        SemanticEvidence::recordCedeObligation(
            CedeObligationStage::CallerTransfer,
            (!callerCeded && !exempt) ? CedeObligationStatus::Violated
                                      : CedeObligationStatus::Fulfilled,
            (!callerCeded && !exempt) ? SemanticReason::MissingExplicitCede
                                      : SemanticReason::CedeConsumed,
            subject, "arg" + std::to_string(argumentIndex + 1),
            getLoc(Call->Args[argumentIndex].get()), SourceLocation{},
            evidenceV2.Spelling, evidenceV2.Transfer, evidenceV2.Source);
      };

  auto checkIndirectCall =
      [&](const std::vector<std::shared_ptr<Type>> &parameterTypes,
          const std::shared_ptr<Type> &returnType,
          CallTransferRoute route) -> std::shared_ptr<Type> {
    Call->ResolvedFn = nullptr;
    Call->ResolvedExtern = nullptr;
    Call->ResolvedShape = nullptr;
    Call->ResolvedCallable = std::make_unique<VariableExpr>(actualCallName);
    Call->ResolvedCallable->Loc = Call->Loc;
    Call->ResolvedCallable->ResolvedName = sym.CodegenName;
    Call->ResolvedCallable->ResolvedBindingID = sym.SymbolID;
    Call->ResolvedCallable->ResolvedType = sym.TypeObj;
    const CallableReceiverMode formalReceiverMode =
        symPtr ? symPtr->CallableReceiver : getCallableReceiverMode(*sym.TypeObj);
    auto isStage1ConcreteIndirectParameter =
        [&](size_t index, const std::shared_ptr<Type> &formalType) -> bool {
      auto expected = resolveType(formalType, false);
      const auto ownership = queryExplicitCedeStage0OwnershipReadOnly(expected);
      if (!m_EnableStage1ExplicitCallerCede || !expected || !expected->IsCede ||
          expected->isUnknown() || expected->isFunction() ||
          expected->isDynFn() || !ownership ||
          *ownership == ValueOwnership::BorrowedView)
        return false;
      if (symPtr && symPtr->IsFunctionParameter) {
        return symPtr->CallableParameterOriginsComplete &&
               index < symPtr->CallableParameterOrigins.size() &&
               symPtr->CallableParameterOrigins[index] ==
                   CallableParameterProvenance::Concrete;
      }
      if (symPtr && symPtr->CallableParameterOriginsComplete) {
        return index < symPtr->CallableParameterOrigins.size() &&
               symPtr->CallableParameterOrigins[index] ==
                   CallableParameterProvenance::Concrete;
      }
      return !CurrentFunction || !CurrentFunction->TemplateOrigin;
    };
    bool hasStage1CedeParameter = false;
    for (size_t index = 0; index < parameterTypes.size(); ++index)
      hasStage1CedeParameter =
          hasStage1CedeParameter ||
          isStage1ConcreteIndirectParameter(index, parameterTypes[index]);
    if (hasStage1CedeParameter && indirectCallRollback)
      indirectCallRollback->arm();

    if (Call->Args.size() != parameterTypes.size()) {
      recordExplicitCedeStage0IndirectTransaction(
          Call, CallName, route, parameterTypes, sym.TypeObj,
          formalReceiverMode,
          stage0CallEntrySnapshot ? &*stage0CallEntrySnapshot : nullptr,
          false);
      for (size_t index = 0;
           index < Call->Args.size() && index < parameterTypes.size();
           ++index) {
        const auto argumentType =
            stage0CallEntrySnapshot &&
                    index < stage0CallEntrySnapshot->ArgumentTypes.size()
                ? stage0CallEntrySnapshot->ArgumentTypes[index]
                : queryShadowCallArgumentType(Call->Args[index].get(),
                                              parameterTypes[index]);
        const bool formalCeded =
            parameterTypes[index] && parameterTypes[index]->IsCede;
        const bool cedeExempt =
            formalCeded && (canImplicitlyPassToCede(argumentType) ||
                            canPreserveBareSignatureCede(argumentType));
        recordShadowCallTransfer(
            Call, Call->ShadowArgumentTransfers,
            static_cast<unsigned>(index + 1), static_cast<unsigned>(index + 1),
            Call->Args[index].get(), argumentType, parameterTypes[index],
            formalCeded, false, Call->isInitArgument(index), false, cedeExempt,
            route, CallName, "arg" + std::to_string(index + 1),
            SourceLocation{}, false);
      }
      error(Call, DiagID::ERR_SEMA_CLOSURE_EXPECTS_ARGUMENTS_BUT_GOT,
            std::to_string(parameterTypes.size()),
            std::to_string(Call->Args.size()));
      markExplicitCedeStage0RouteValidationComplete(Call);
      return resolveType(returnType, false);
    }

    CallArgumentRollbackGuard explicitRollback(*this, Call->Args);
    std::vector<bool> formalCeded(parameterTypes.size(), false);
    std::vector<std::string> formalNames(parameterTypes.size());
    for (size_t index = 0; index < parameterTypes.size(); ++index) {
      formalCeded[index] = parameterTypes[index] &&
                           parameterTypes[index]->IsCede;
      formalNames[index] = "arg" + std::to_string(index + 1);
    }
    recordExplicitCedeStage0IndirectTransaction(
        Call, CallName, route, parameterTypes, sym.TypeObj,
        formalReceiverMode,
        stage0CallEntrySnapshot ? &*stage0CallEntrySnapshot : nullptr, true);

    if (!preflightExplicitCallCedeAliases(Call->Args, formalCeded,
                                          formalNames)) {
      markExplicitCedeStage0RouteValidationComplete(Call);
      return resolveType(returnType, false);
    }

    const bool signatureIndirectSlice =
        m_EnableSignatureDrivenCallCede && !Call->Args.empty() && symPtr &&
        sym.TypeObj && !m_IsPrecomputingCaptures &&
        m_D3SpeculativeCallDepth == 0 && CurrentModule &&
        !CurrentModule->IsInterface;
    struct PendingIndirectCede {
      size_t Index = 0;
      std::shared_ptr<Type> ArgumentType;
      std::shared_ptr<Type> FormalType;
      bool RequireExplicitNamedSource = false;
    };
    std::vector<PendingIndirectCede> pending;
    std::vector<bool> planned(Call->Args.size(), false);
    std::vector<std::pair<AccessPath, size_t>> paths;
    const size_t diagnosticStart = DiagnosticEngine::records().size();

    for (size_t i = 0; i < Call->Args.size(); ++i) {
      Call->Args[i] = foldGenericConstant(std::move(Call->Args[i]));
      auto expectedTy = resolveType(parameterTypes[i], false);
      bool oldAllowPermissionSuffix = m_AllowPermissionSuffix;
      m_AllowPermissionSuffix =
          hasExplicitCallArgumentWriteSigil(Call->Args[i].get());
      auto argTy = checkArgumentWithHandleCapture(
          Call->Args[i].get(), expectedTy,
          expectedTy && expectedTy->isUniquePtr(),
          expectedTy && expectedTy->IsCede);
      m_AllowPermissionSuffix = oldAllowPermissionSuffix;

      const bool stage1ExplicitIndirectParameter =
          isStage1ConcreteIndirectParameter(i, expectedTy);

      if (signatureIndirectSlice && expectedTy && expectedTy->IsCede &&
          elaborateSignatureDrivenCedeArgument(
              Call->Args[i], argTy, expectedTy, false,
              stage1ExplicitIndirectParameter)) {
        planned[i] = true;
        pending.push_back(
            {i, argTy, expectedTy, stage1ExplicitIndirectParameter});
      }
      AccessPath path =
          canonicalizeAccessPath(makeAccessPath(Call->Args[i].get()));
      if (path)
        paths.push_back({path, i});

      checkIndirectCedeArgument(i, argTy, expectedTy, planned[i],
                                stage1ExplicitIndirectParameter);
      const bool namedStage1Source =
          stage1ExplicitIndirectParameter && expectedTy && expectedTy->IsCede &&
          dynamic_cast<CedeExpr *>(Call->Args[i].get()) == nullptr &&
          isStage1NamedSource(Call->Args[i].get());
      const bool cedeExempt = expectedTy && expectedTy->IsCede &&
                              !namedStage1Source &&
                              (canImplicitlyPassToCede(argTy) ||
                               canPreserveBareSignatureCede(argTy));
      recordShadowCallTransfer(
          Call, Call->ShadowArgumentTransfers,
          static_cast<unsigned>(i + 1), static_cast<unsigned>(i + 1),
          Call->Args[i].get(), argTy, expectedTy,
          expectedTy && expectedTy->IsCede, false, Call->isInitArgument(i),
          false, cedeExempt, route, CallName,
          "arg" + std::to_string(i + 1), SourceLocation{}, false);

      AccessCapability declaredCapability =
          getAccessCapability(Call->Args[i].get(), true);
      AccessCapability argCapability =
          getAccessCapability(Call->Args[i].get());
      AccessIntent argIntent = getAccessIntent(Call->Args[i].get());
      const bool paramIsHatted =
          expectedTy->isPointer() || expectedTy->isSmartPointer() ||
          expectedTy->isReference();
      const bool paramNeedsPayload =
          paramIsHatted
              ? (expectedTy->getPointeeType() &&
                 expectedTy->getPointeeType()->IsWritable)
              : expectedTy->IsWritable;
      const bool lacksHandleCapability =
          paramIsHatted && expectedTy->IsWritable &&
          (!declaredCapability.HandleRebindable ||
           !argCapability.HandleRebindable || !argIntent.HandleRebind);
      const bool lacksPayloadCapability =
          paramNeedsPayload &&
          (!declaredCapability.PayloadWritable ||
           !argCapability.PayloadWritable || !argIntent.PayloadWrite);
      if (lacksHandleCapability || lacksPayloadCapability) {
        error(Call->Args[i].get(),
              DiagID::ERR_SEMA_TYPE_MISMATCH_FOR_ARGUMENT_EXPECTED_GOT,
              std::to_string(i + 1), expectedTy->getSoulName(),
              argTy->getSoulName());
      }
      validateCallArgumentMutSigil(Call->Args[i].get(), paramNeedsPayload, "",
                                   SourceLocation(), Call->Loc, i);
      if (!isTypeCompatible(parameterTypes[i], argTy)) {
        DiagnosticEngine::report(
            getLoc(Call->Args[i].get()), DiagID::ERR_TYPE_MISMATCH,
            "Argument " + std::to_string(i + 1),
            parameterTypes[i]->getSoulName(), argTy->getSoulName());
        HasError = true;
      }
    }

    for (size_t left = 0; left < paths.size(); ++left) {
      for (size_t right = left + 1; right < paths.size(); ++right) {
        const auto &[leftPath, leftIndex] = paths[left];
        const auto &[rightPath, rightIndex] = paths[right];
        if (!PALCheckerState.pathsOverlap(leftPath, rightPath) ||
            (!planned[leftIndex] && !planned[rightIndex]))
          continue;
        error(Call->Args[rightIndex].get(),
              DiagID::ERR_CALL_ARGUMENT_ALIAS_CONFLICT,
              rightPath.toLegacyString(), leftPath.toLegacyString());
      }
    }
    for (const auto &entry : pending) {
      AccessPath path = canonicalizeAccessPath(
          makeAccessPath(Call->Args[entry.Index].get()));
      if (path) {
        if (auto conflict = PALCheckerState.verifyInvalidation(path))
          error(Call->Args[entry.Index].get(), DiagID::ERR_MOVE_BORROWED,
                conflict->displayPath());
      }
    }
    if (!pending.empty()) {
      const auto &records = DiagnosticEngine::records();
      const bool hasError =
          std::any_of(records.begin() +
                          std::min(diagnosticStart, records.size()),
                      records.end(), [](const auto &record) {
                        return record.Level == DiagLevel::Error;
                      });
      if (!hasError) {
        for (const auto &entry : pending)
          elaborateSignatureDrivenCedeArgument(
              Call->Args[entry.Index], entry.ArgumentType, entry.FormalType,
              true, entry.RequireExplicitNamedSource);
      }
    }
    markExplicitCedeStage0RouteValidationComplete(Call);
    return resolveType(returnType, false);
  };

  if (!Fn && !Ext && !Sh) {
    if (sym.TypeObj && sym.TypeObj->typeKind == toka::Type::Function) {
      auto fnTy = std::dynamic_pointer_cast<toka::FunctionType>(sym.TypeObj);
      return checkIndirectCall(fnTy->ParamTypes, fnTy->ReturnType,
                               CallTransferRoute::IndirectFunction);
    } else if (sym.TypeObj && sym.TypeObj->typeKind == toka::Type::DynFn) {
      auto fnTy = std::dynamic_pointer_cast<toka::DynFnType>(sym.TypeObj);
      return checkIndirectCall(fnTy->ParamTypes, fnTy->ReturnType,
                               CallTransferRoute::IndirectDynFunction);
    }

    if (CallName != "unknown") {
      DiagnosticEngine::report(getLoc(Call), DiagID::ERR_UNDECLARED, CallName);
      HasError = true;
    }
    return toka::Type::fromString("unknown");
  }

  const bool isGenericDirectCall =
      Fn && (!Fn->GenericParams.empty() || Fn->TemplateOrigin);
  const bool directHasReceiverPoststate = Fn && std::any_of(
      Fn->ReturnContract.Routes.begin(), Fn->ReturnContract.Routes.end(),
      [](const ReturnDependencyRouteSyntax &route) {
        return route.Target.Kind ==
               ReturnDependencyTargetKind::ReceiverPoststate;
      });
  const bool directHasExternalRoute = Fn && std::any_of(
      Fn->ReturnContract.Routes.begin(), Fn->ReturnContract.Routes.end(),
      [](const ReturnDependencyRouteSyntax &route) {
        if (route.Target.Kind ==
            ReturnDependencyTargetKind::ReceiverPoststate) return true;
        return route.Target.Kind == ReturnDependencyTargetKind::ReturnValue &&
            std::any_of(route.Sources.begin(), route.Sources.end(),
                [](const DependencyPathSyntax &source) {
                  return source.Members.size() == 1 &&
                         source.Members.front() == "external";
                });
      });
  const bool isTaskResultCall = m_EnableStage1ExplicitCallerCede && Fn && std::any_of(Fn->Args.begin(), Fn->Args.end(),
      [&](const auto &argument) { return taskResultType(argument.ResolvedType) != nullptr; });
  if (!directArgumentRollback)
    directArgumentRollback.emplace(*this, Call->Args,
                                   isGenericDirectCall || isTaskResultCall ||
                                       directHasReceiverPoststate || m_HasBoundDyn);

  // 5. Synthesize FunctionType
  // ParamTypes, ReturnType
  std::vector<std::shared_ptr<toka::Type>> ParamTypes;
  std::shared_ptr<toka::Type> ReturnType;
  bool IsVariadic = false;
  std::vector<std::shared_ptr<toka::Type>> precheckedArgTypes(Call->Args.size());

  // [NEW] Generic Instantiation
  if (Fn && !Fn->GenericParams.empty()) {
    D3SpeculativeCallScope genericSpeculativeScope(m_D3SpeculativeCallDepth);
    const unsigned genericExpectedArgumentCount =
        static_cast<unsigned>(Fn->Args.size());
    const bool publishFinalGenericArgumentTransactions =
        SemanticEvidence::isCallTransferShadowEnabled() &&
        stage0CallEntrySnapshot.has_value();
    const bool prepareGenericBodyQualification =
        SemanticEvidence::isGenericBodyCallQualificationEnabled();
    const bool promoteGenericBodyQualification =
        prepareGenericBodyQualification &&
        publishFinalGenericArgumentTransactions &&
        (m_Stage0GenericBodyQualificationPromotionScopes.empty() ||
         m_Stage0GenericBodyQualificationPromotionScopes.back());
    const bool journalSelectedGenericEvidence =
        publishFinalGenericArgumentTransactions ||
        (SemanticEvidence::isNonCallTransferShadowEnabled() &&
         m_D3SpeculativeCallDepth == 1);
    Stage0CallTransferJournal genericArgumentJournal(
        journalSelectedGenericEvidence);
    auto recordGenericResolutionRejection = [&](const char *rejection) {
      Stage0FinalGenericArgumentScope genericRejectionScope(
          m_Stage0FinalGenericArgumentPermitDepths, m_D3SpeculativeCallDepth,
          publishFinalGenericArgumentTransactions);
      recordExplicitCedeStage0GenericResolutionRejection(
          Call, CallName,
          stage0CallEntrySnapshot ? &*stage0CallEntrySnapshot : nullptr,
          genericExpectedArgumentCount, rejection);
    };
    std::vector<std::shared_ptr<toka::Type>> TypeArgs;
    bool deductionFailed = false;

    if (!Call->GenericArgs.empty()) {
      // Explicit Instantiation
      // The public thread intrinsic retains its actual callable type rather
      // than coercing consuming/shared/mutable values through one facade.
      // Only this resolved compiler boundary has an inferred carrier slot;
      // ordinary generic function arity rules are unchanged.
      const bool inferThreadCarrier = Fn->PublicThread == PublicThreadKind::Spawn &&
          Fn->GenericParams.size() == 2 && Call->GenericArgs.size() == 1 &&
          Fn->Args.size() == 1 && Call->Args.size() == 1;
      if (Call->GenericArgs.size() != Fn->GenericParams.size() && !inferThreadCarrier) {
        DiagnosticEngine::report(getLoc(Call), DiagID::NOTE_GENERIC, Fn->Name, Fn->GenericParams.size(), Call->GenericArgs.size());
        HasError = true;
        directArgumentRollback->reject();
        genericArgumentJournal.rollback();
        recordGenericResolutionRejection("GenericTypeArgumentCountMismatch");
        return toka::Type::fromString("unknown");
      }
      for (size_t i = 0; i < Call->GenericArgs.size(); ++i) {
        std::string argStr = Call->GenericArgs[i];
        if (Fn->GenericParams[i].IsConst) {
          // Pass the literal value directly as the "Type" name for
          // mangling
          TypeArgs.push_back(toka::Type::fromString(argStr));
        } else {
          std::shared_ptr<toka::Type> explicitType;
          if (i < Call->GenericArgSyntax.size() &&
              Call->GenericArgSyntax[i].ArgumentKind ==
                  TypeArgumentSyntax::Kind::Type &&
              Call->GenericArgSyntax[i].Type) {
            explicitType =
                toka::Type::fromSyntax(Call->GenericArgSyntax[i].Type);
          } else {
            explicitType = toka::Type::fromString(argStr);
          }
          TypeArgs.push_back(resolveType(explicitType));
        }
      }
      if (inferThreadCarrier) {
        Stage0FinalGenericArgumentScope finalArgumentScope(
            m_Stage0FinalGenericArgumentPermitDepths, m_D3SpeculativeCallDepth,
            publishFinalGenericArgumentTransactions);
        const bool oldAllow = m_AllowPermissionSuffix;
        m_AllowPermissionSuffix = hasExplicitCallArgumentWriteSigil(Call->Args[0].get());
        // T supplies contextual return typing for a fresh nullary closure,
        // not evidence that its body or lifetime is valid. Normal closure
        // checking and the actual invoke/result checks still decide that.
        if (auto *closure = findClosureExpr(Call->Args[0].get()); closure &&
            (closure->ReturnType.empty() || closure->ReturnType == "unknown"))
          closure->ReturnType = TypeArgs.front()->toString();
        auto actual = checkArgumentWithHandleCapture(Call->Args[0].get(), nullptr, false, true);
        m_AllowPermissionSuffix = oldAllow;
        precheckedArgTypes[0] = actual;
        TypeArgs.push_back(actual);
      }
    } else {
      // Type Deduction
      Stage0FinalGenericArgumentScope finalGenericArgumentScope(
          m_Stage0FinalGenericArgumentPermitDepths, m_D3SpeculativeCallDepth,
          publishFinalGenericArgumentTransactions);
      std::map<std::string, std::shared_ptr<toka::Type>> Deduced;

      for (size_t i = 0; i < Call->Args.size() && i < Fn->Args.size(); ++i) {
        const auto &Param = Fn->Args[i];
        std::string PType = Param.Type;
        // [FIX] Parse Sigils from PType string (since Parser might
        // leave them in string)
        bool locIsRawPointer = Param.IsRawPointer;
        bool locIsUnique = Param.IsUnique;
        bool locIsShared = Param.IsShared;
        bool locIsReference = Param.IsReference;

        while (PType.size() > 1 && (PType[0] == '*' || PType[0] == '^' ||
                                    PType[0] == '~' || PType[0] == '&')) {
          if (PType[0] == '*')
            locIsRawPointer = true;
          else if (PType[0] == '^')
            locIsUnique = true;
          else if (PType[0] == '~')
            locIsShared = true;
          else if (PType[0] == '&')
            locIsReference = true;
          PType = PType.substr(1);
        }

        // Check if PType is a generic param. Morphic params keep their
        // source name as 'T, but canonical binding positions use T.
        bool isGeneric = false;
        std::string genericKey;
        for (const auto &gp : Fn->GenericParams) {
          if (gp.Name == PType ||
              (gp.IsMorphic && !gp.Name.empty() && gp.Name[0] == '\'' &&
               gp.Name.substr(1) == PType)) {
            isGeneric = true;
            genericKey = gp.Name;
            break;
          }
        }

        if (!isGeneric) {
          // A generic parameter may be carried by a single-parameter shape
          // such as TaskHandle<'T>.  The ordinary direct-T deduction above
          // deliberately stays simple, but this common wrapper form must not
          // force callers to spell a redundant type argument just to hand a
          // typed handle to a generic library function.
          const size_t open = PType.find('<');
          const size_t close = PType.rfind('>');
          if (open != std::string::npos && close == PType.size() - 1 &&
              PType.find(',', open) == std::string::npos) {
            const std::string outer = PType.substr(0, open);
            const std::string inner = PType.substr(open + 1, close - open - 1);
            std::string matchedGeneric;
            for (const auto &gp : Fn->GenericParams) {
              if (inner == gp.Name ||
                  (gp.IsMorphic && !gp.Name.empty() && gp.Name[0] == '\'' &&
                   inner == gp.Name.substr(1))) {
                matchedGeneric = gp.Name;
                break;
              }
            }

            if (!matchedGeneric.empty()) {
              Call->Args[i] = foldGenericConstant(std::move(Call->Args[i]));
              bool oldAllowPermissionSuffix = m_AllowPermissionSuffix;
              m_AllowPermissionSuffix =
                  hasExplicitCallArgumentWriteSigil(Call->Args[i].get());
              auto argType = checkArgumentWithHandleCapture(
                  Call->Args[i].get(), nullptr, Param.IsUnique,
                  Param.IsCeded, Param.IsReference && Param.IsValueMutable);
              m_AllowPermissionSuffix = oldAllowPermissionSuffix;
              precheckedArgTypes[i] = argType;
              std::shared_ptr<toka::Type> candidate;
              auto argShape = std::dynamic_pointer_cast<ShapeType>(
                  argType ? argType->getSoulType() : nullptr);
              if (argShape && argShape->Decl &&
                  argShape->Decl->InstantiationTemplate &&
                  (argShape->Decl->InstantiationTemplate->Name == outer ||
                   argShape->Decl->InstantiationTemplate->CodegenName ==
                       outer) &&
                  argShape->Decl->InstantiationArgs.size() == 1) {
                candidate = argShape->Decl->InstantiationArgs.front();
              } else if (argShape && argShape->Name == outer &&
                         argShape->GenericArgs.size() == 1) {
                candidate = argShape->GenericArgs.front();
              }

              // Compatibility fallback for legacy primitive instances whose
              // physical name remains reversibly encoded as Outer_M_T.
              if (!candidate && argType && !argType->isUnknown()) {
                const std::string argName =
                    Type::stripMorphology(argType->toString());
                const std::string prefix = outer + "_M_";
                if (argName.rfind(prefix, 0) == 0) {
                  candidate = resolveType(toka::Type::fromString(
                      argName.substr(prefix.size())));
                }
              }
              if (candidate) {
                candidate = candidate->withAttributes(
                    false, candidate->IsNullable, candidate->IsBlocked);
                if (Deduced.count(matchedGeneric)) {
                  if (!Deduced[matchedGeneric]->equals(*candidate)) {
                    error(Call, DiagID::ERR_SEMA_TYPE_DEDUCTION_CONFLICT_FOR_VS,
                          matchedGeneric, Deduced[matchedGeneric]->toString(),
                          candidate->toString());
                    deductionFailed = true;
                  }
                } else {
                  Deduced[matchedGeneric] = candidate;
                }
              }
            }
          }
          continue;
        }

        if (auto *todo = dynamic_cast<TodoExpr *>(Call->Args[i].get())) {
          SemanticEvidence::recordTodoGoal(
              todo->TodoId, TodoGoalStatus::Underconstrained, false, "", "",
              "", false, false, false, {}, todo->Loc);
          error(Call->Args[i].get(), DiagID::ERR_TYPED_TODO_UNDERCONSTRAINED);
          deductionFailed = true;
          continue;
        }

        Call->Args[i] = foldGenericConstant(std::move(Call->Args[i])); // [FIX]
        bool oldAllowPermissionSuffix = m_AllowPermissionSuffix;
        m_AllowPermissionSuffix =
            hasExplicitCallArgumentWriteSigil(Call->Args[i].get());
        auto argType = checkArgumentWithHandleCapture(
            Call->Args[i].get(), nullptr, locIsUnique, Param.IsCeded,
            Param.IsReference && Param.IsValueMutable);
        m_AllowPermissionSuffix = oldAllowPermissionSuffix;
        precheckedArgTypes[i] = argType;
        if (!argType || argType->isUnknown())
          continue;

        if (isGeneric) {
          // Strict Match: T matches ArgType
          // Need to account for morphology stripping on Param/Arg side?
          // If Param is `x: T`, and Arg is `i32`, T=i32.
          // If Param is `x: ^T`, and Arg is `^i32`?
          //   Param.IsUnique is true. Param.Type is T.
          //   ArgType is UniquePointer(i32).
          //   We must strip ArgType morphology to find T.

          std::shared_ptr<toka::Type> candidate = argType;

          // Strip Param Morphology from Candidate
          if (locIsRawPointer) {
            if (candidate->isRawPointer())
              candidate = candidate->getPointeeType();
            else if (candidate->isReference()) // Allow &T -> *T decay
                                               // for deduction
              candidate = candidate->getPointeeType();
            else
              continue; // Mismatch handled later
          }
          if (locIsUnique) {
            if (candidate->isUniquePtr())
              candidate = candidate->getPointeeType();
            else
              continue;
          }
          if (locIsShared) {
            if (candidate->isSharedPtr())
              candidate = candidate->getPointeeType();
            else
              continue;
          }
          if (locIsReference) {
            if (candidate->isReference())
              candidate = candidate->getPointeeType();
          }

          // Generic Decay: strip interior writability flags for T
          candidate = candidate->withAttributes(false, candidate->IsNullable, candidate->IsBlocked);

          // Deduce
          if (Deduced.count(genericKey)) {
            if (!Deduced[genericKey]->equals(*candidate)) {
              error(Call, DiagID::ERR_SEMA_TYPE_DEDUCTION_CONFLICT_FOR_VS, genericKey, Deduced[genericKey]->toString(), candidate->toString());
              deductionFailed = true;
            }
          } else {
            Deduced[genericKey] = candidate;
          }
        }
      }

      if (!deductionFailed) {
        for (const auto &gp : Fn->GenericParams) {
          if (!Deduced.count(gp.Name)) {
            error(Call, DiagID::ERR_SEMA_FAILED_TO_DEDUCE_TYPE_FOR_GENERIC_PARAMET, gp.Name);
            deductionFailed = true;
          } else {
            TypeArgs.push_back(Deduced[gp.Name]);
          }
        }
      }
    }

    if (!deductionFailed) {
      const size_t instantiationDiagnosticStart =
          DiagnosticEngine::records().size();
      const auto instantiation = instantiateGenericFunction(
          Fn, TypeArgs, Call, prepareGenericBodyQualification,
          promoteGenericBodyQualification);
      Fn = instantiation.Instance;
      if (!Fn) {
        directArgumentRollback->reject();
        genericArgumentJournal.rollback();
        recordGenericResolutionRejection("GenericInstantiationFailed");
        return toka::Type::fromString("unknown");
      }

      const auto &instantiationDiagnostics = DiagnosticEngine::records();
      const bool instantiationReportedError =
          std::any_of(instantiationDiagnostics.begin() +
                          std::min(instantiationDiagnosticStart,
                                   instantiationDiagnostics.size()),
                      instantiationDiagnostics.end(), [](const auto &record) {
                        return record.Level == DiagLevel::Error;
                      });

      // [FIX] Update the Call AST to point to the mangled instance name
      // otherwise CodeGen will attempt to call the generic template
      // name
      Call->Callee = Fn->Name;
      const bool isAdmittedSyncFreeFunction =
          Fn && Fn->NativeSyncFactory == NativeSyncFactoryKind::None &&
          Fn->Effect == EffectKind::None &&
          Fn->ReturnContract.Effect == EffectKind::None;
      const bool specializationValidated =
          instantiation.Validation ==
              GenericSpecializationValidationState::Valid ||
          (instantiation.Validation ==
               GenericSpecializationValidationState::InFlight &&
           isAdmittedSyncFreeFunction);
      const bool bodyQualificationComplete =
          !promoteGenericBodyQualification ||
          instantiation.BodyQualification ==
              GenericBodyQualificationState::Complete ||
          (instantiation.Validation ==
               GenericSpecializationValidationState::InFlight &&
           isAdmittedSyncFreeFunction);
      if (!specializationValidated || instantiationReportedError ||
          !bodyQualificationComplete) {
        directArgumentRollback->reject();
        genericArgumentJournal.rollback();
        if (SemanticEvidence::isCallTransferShadowEnabled() &&
            stage0CallEntrySnapshot)
          m_Stage0InvalidGenericSpecializationCalls.insert(Call);
      } else {
        genericArgumentJournal.commit();
      }
    } else {
      HasError = true;
      directArgumentRollback->reject();
      genericArgumentJournal.rollback();
      recordGenericResolutionRejection("GenericDeductionFailed");
      return toka::Type::fromString("unknown");
    }
  }

  if (Fn) {
    Call->ResolvedFn = Fn;
    if (Fn->IsUnsafe && !m_InUnsafeContext) {
      error(Call, DiagID::ERR_UNSAFE_CALL_REQUIRES_CONTEXT, Fn->Name);
      if (directArgumentRollback)
        directArgumentRollback->reject();
      return toka::Type::fromString("unknown");
    }
    std::string fnId = !Fn->CodegenName.empty() ? Fn->CodegenName : Fn->Name;
    markHandleGrammarFunctionReachable(fnId);
    for (auto &arg : Fn->Args) {
      ParamTypes.push_back(arg.ResolvedType
                               ? resolveType(arg.ResolvedType)
                               : resolveType(
                                     Sema::synthesizePhysicalTypeObject(arg)));
    }
    ReturnType = Fn->ResolvedReturnType
                     ? Fn->ResolvedReturnType
                     : resolveType(Fn->ReturnTypeSyntax
                                       ? toka::Type::fromSyntax(
                                             Fn->ReturnTypeSyntax)
                                       : toka::Type::fromString(
                                             Fn->ReturnType));
    IsVariadic = Fn->IsVariadic;

    // [Effect] Concurrency Check for Function Call
    if (Fn->Effect != EffectKind::None && !m_IsConsumingEffect && !m_IsPrecomputingCaptures) {
      error(Call, DiagID::ERR_DANGLING_EFFECT, Fn->Name);
      recordDecision(Call, SemanticRuleID::AsyncEffect001,
                     SemanticOperation::EffectConsumption,
                     SemanticDecision::Reject, SemanticReason::DanglingEffect,
                     Fn->Name);
    } else if (Fn->Effect != EffectKind::None && m_IsConsumingEffect &&
               !m_IsPrecomputingCaptures) {
      recordDecision(Call, SemanticRuleID::AsyncEffect001,
                     SemanticOperation::EffectConsumption,
                     SemanticDecision::Allow, SemanticReason::NoConflict,
                     Fn->Name);
    }
  } else if (Ext) {
    Call->ResolvedExtern = Ext;
    for (auto &arg : Ext->Args) {
      ParamTypes.push_back(
          resolveType(Sema::synthesizePhysicalTypeObject(arg)));
    }
    ReturnType = resolveType(Ext->ReturnTypeSyntax
                                 ? toka::Type::fromSyntax(Ext->ReturnTypeSyntax)
                                 : toka::Type::fromString(Ext->ReturnType));
    IsVariadic = Ext->IsVariadic;

    // [Effect] Concurrency Check for Extern Call
    if (Ext->Effect != EffectKind::None && !m_IsConsumingEffect && !m_IsPrecomputingCaptures) {
      error(Call, DiagID::ERR_DANGLING_EFFECT, Ext->Name);
      recordDecision(Call, SemanticRuleID::AsyncEffect001,
                     SemanticOperation::EffectConsumption,
                     SemanticDecision::Reject, SemanticReason::DanglingEffect,
                     Ext->Name);
    } else if (Ext->Effect != EffectKind::None && m_IsConsumingEffect &&
               !m_IsPrecomputingCaptures) {
      recordDecision(Call, SemanticRuleID::AsyncEffect001,
                     SemanticOperation::EffectConsumption,
                     SemanticDecision::Allow, SemanticReason::NoConflict,
                     Ext->Name);
    }
  } else if (Sh) {
    if (!checkVisibility(Call, Sh)) {
      return toka::Type::fromString("unknown");
    }

    // [NEW] Instantiate Generic Shape Constructor
    if (!Sh->GenericParams.empty() && !Call->GenericArgs.empty()) {
      std::vector<std::shared_ptr<toka::Type>> typeArgs;
      for (const auto &s : Call->GenericArgs) {
        typeArgs.push_back(toka::Type::fromString(resolveType(s)));
      }
      auto genericShape = std::make_shared<toka::ShapeType>(Sh->Name, typeArgs);
      auto resolved = resolveType(genericShape);
      if (auto rs = std::dynamic_pointer_cast<toka::ShapeType>(resolved)) {
        if (rs->Decl) {
          Sh = rs->Decl;
          Call->ResolvedShape = Sh;
          Call->Callee = rs->Name; // Update for CodeGen lookup
        }
      }
    }

    // Constructor: Params = Members, Return = ShapeName
    if (Sh->Kind == ShapeKind::Struct) {
      Call->ResolvedShape = Sh;

      // [NEW] Single Argument Isomorphic Copy / Move Constructor intercept
      if (Call->Args.size() == 1) {
          auto *argExpr = Call->Args[0].get();
          auto argType = checkExpr(argExpr);
          if (argType) {
              std::string expectedBase = Sh->Name;
              std::string actualBase = argType->getSoulName();
              if (actualBase == expectedBase && actualBase != "unknown") {
                  if (!proveSlice4CopyType(argType)) {
                    error(Call, DiagID::ERR_GENERIC_SEMA,
                          "implicit shape copy requires a proven @Copy witness");
                    return toka::Type::fromString("unknown");
                  }
                  Call->IsIsomorphicCopy = true;
                  return toka::Type::fromString(resolveType(Sh->Name));
              }
          }
      }

      // Check for pun eligibility vs positional prohibition
      // Pure-syntax rule:
      // - 0 arguments: allowed only if Sh->Members.empty()
      // - 1 argument:
      //   - If BinaryExpr "=" or ElisionExpr "..": allowed
      //   - Else: single bare argument is NEVER a pun -> report ERR_STRUCT_POSITIONAL_INIT_PROHIBITED (E042A)
      // - >= 2 arguments:
      //   - Each arg must be either BinaryExpr "=", ElisionExpr "..", or VariableExpr (pun).
      //   - Any other expression (literal, binary op, etc.) -> report ERR_STRUCT_POSITIONAL_INIT_PROHIBITED (E042A).

      bool isSingleArg = (Call->Args.size() == 1);
      if (isSingleArg) {
        auto *firstArg = Call->Args[0].get();
        bool isNamed = false;
        if (auto *bin = dynamic_cast<BinaryExpr *>(firstArg)) {
          if (bin->Op == "=" && dynamic_cast<VariableExpr *>(bin->LHS.get()))
            isNamed = true;
        } else if (dynamic_cast<ElisionExpr *>(firstArg)) {
          isNamed = true;
        }
        if (!isNamed) {
          DiagnosticEngine::report(getLoc(firstArg), DiagID::ERR_STRUCT_POSITIONAL_INIT_PROHIBITED, Sh->Name);
          HasError = true;
          return toka::Type::fromString("unknown");
        }
      }

      std::vector<std::pair<std::string, std::unique_ptr<Expr>>> members;
      for (size_t i = 0; i < Call->Args.size(); ++i) {
        auto *argExpr = Call->Args[i].get();
        if (dynamic_cast<ElisionExpr *>(argExpr)) {
          members.push_back({"..", std::move(Call->Args[i])});
          continue;
        }
        if (auto *bin = dynamic_cast<BinaryExpr *>(argExpr)) {
          if (bin->Op == "=") {
            if (auto *varLHS = dynamic_cast<VariableExpr *>(bin->LHS.get())) {
              members.push_back({varLHS->Name, std::move(bin->RHS)});
              continue;
            }
          }
        }
        if (auto *var = dynamic_cast<VariableExpr *>(argExpr)) {
          members.push_back({var->Name, std::move(Call->Args[i])});
          continue;
        }

        // Positional expression prohibited
        DiagnosticEngine::report(getLoc(argExpr), DiagID::ERR_STRUCT_POSITIONAL_INIT_PROHIBITED, Sh->Name);
        HasError = true;
        return toka::Type::fromString("unknown");
      }

      // Check for non-final elision (.. must be at the very end)
      for (size_t i = 0; i < members.size(); ++i) {
        if (members[i].first == ".." && i != members.size() - 1) {
          error(members[i].second ? members[i].second.get() : Call, DiagID::ERR_ELISION_NOT_AT_END);
        }
      }

      // Route through the exact single-source checkStructInit
      InitStructExpr syntheticInit(Sh->Name, std::move(members));
      syntheticInit.Loc = Call->Loc;
      std::map<std::string, uint64_t> memberMasks;
      auto resultType = checkStructInit(&syntheticInit, Sh, Sh->Name, memberMasks);

      // Reconstruct Call->Args as canonical BinaryExpr("=", var, val)
      std::vector<std::unique_ptr<Expr>> canonicalArgs;
      std::vector<AggregateTransferKind> canonicalTransfers;
      for (size_t i = 0; i < syntheticInit.Members.size(); ++i) {
        auto &pair = syntheticInit.Members[i];
        if (pair.first == "..") continue;
        auto nameVar = std::make_unique<VariableExpr>(pair.first);
        auto bin = std::make_unique<BinaryExpr>("=", std::move(nameVar), std::move(pair.second));
        canonicalArgs.push_back(std::move(bin));
        canonicalTransfers.push_back(
            i < syntheticInit.MemberTransfers.size()
                ? syntheticInit.MemberTransfers[i]
                : AggregateTransferKind::Unqualified);
      }
      Call->Args = std::move(canonicalArgs);
      Call->ArgumentTransfers = std::move(canonicalTransfers);
      Call->ResolvedShape = Sh;

      if (TypeAliasMap.count(OriginalName) &&
          TypeAliasMap[OriginalName].IsStrong) {
        resultType = resolveType(toka::Type::fromString(OriginalName), false);
        if (auto nominal = std::dynamic_pointer_cast<ShapeType>(resultType);
            nominal && nominal->Decl)
          proveSlice4Copy(nominal->Decl);
      }
      return resultType;
    } else if (Sh->Kind == ShapeKind::Union) {

      if (Call->Args.size() != 1) {
        error(Call, DiagID::ERR_SEMA_UNION_REQUIRES_EXACTLY_ONE_ARGUMENT, CallName);
        return toka::Type::fromString("()");
      }
      Expr *argExpr = Call->Args[0].get();
      Expr *valExpr = argExpr;
      std::string fieldName = "";
      bool isNamed = false;

      // Detect Named Arg: variant = value
      if (auto *bin = dynamic_cast<BinaryExpr *>(argExpr)) {
        if (bin->Op == "=") {
          if (auto *var = dynamic_cast<VariableExpr *>(bin->LHS.get())) {
            fieldName = var->Name;
            valExpr = bin->RHS.get();
            isNamed = true;
          }
        }
      }

      int matchedIdx = -1;
      std::shared_ptr<toka::Type> argType = checkExpr(valExpr);

      if (isNamed) {
        for (int i = 0; i < (int)Sh->Members.size(); ++i) {
          if (Sh->Members[i].Name == fieldName) {
            matchedIdx = i;
            break;
          }
        }
        if (matchedIdx == -1) {
          error(argExpr, DiagID::ERR_SEMA_UNION_HAS_NO_VARIANT_NAMED, Sh->Name, fieldName);
          return toka::Type::fromString("unknown");
        }

        auto memType = getPhysicalType(Sh->Members[matchedIdx]);
        if (!isTypeCompatible(memType, argType)) {
          error(valExpr, DiagID::ERR_SEMA_TYPE_MISMATCH_FOR_UNION_VARIANT_EXPECTED, fieldName, memType->toString(), argType->toString());
        }

        // 1. Calculate legacy union storage size
        uint64_t unionSize = 0;
        for (auto &m : Sh->Members) {
          auto mT = getPhysicalType(m);
          uint64_t s = getTypeSize(mT);
          if (s > unionSize)
            unionSize = s;
        }

        // 2. Calculate Initialized Variant Size
        // memType is the type of the variant we are initializing
        uint64_t variantSize = getTypeSize(memType);

        if (variantSize < unionSize) {
          DiagnosticEngine::report(getLoc(Call), DiagID::ERR_UNION_PARTIAL_INIT,
                                   Sh->Name, fieldName, variantSize, unionSize);
          HasError = true;
        }

        Call->MatchedMemberIdx = matchedIdx;
      } else {
        // Heuristic matching for positional arg
        int exactMatchIdx = -1;
        int exactMatchCount = 0;
        int fitMatchIdx = -1;
        int fitMatchCount = 0;

        for (int i = 0; i < (int)Sh->Members.size(); ++i) {
          auto memType = getPhysicalType(Sh->Members[i]);
          if (!memType)
            continue;

          if (argType->equals(*memType)) {
            exactMatchCount++;
            if (exactMatchIdx == -1)
              exactMatchIdx = i;
          } else if (isTypeCompatible(memType, argType)) {
            fitMatchCount++;
            if (fitMatchIdx == -1)
              fitMatchIdx = i;
          }
        }

        if (exactMatchCount == 1) {
          Call->MatchedMemberIdx = exactMatchIdx;
        } else if (exactMatchCount > 1) {
          error(Call, DiagID::ERR_SEMA_AMBIGUOUS_UNION_CONSTRUCTOR_MULTIPLE_EXAC, argType->toString());
          HasError = true;
          return toka::Type::fromString("unknown");
        } else if (fitMatchCount == 1) {
          Call->MatchedMemberIdx = fitMatchIdx;
        } else if (fitMatchCount > 1) {
          error(Call, DiagID::ERR_SEMA_AMBIGUOUS_UNION_CONSTRUCTOR_MULTIPLE_SAFE, argType->toString());
          HasError = true;
          return toka::Type::fromString("unknown");
        } else {
          error(Call, DiagID::ERR_SEMA_NO_MATCHING_MEMBER_FOUND_IN_UNION_FOR_TYP, Sh->Name, argType->toString());
          HasError = true;
          return toka::Type::fromString("unknown");
        }
      }

      return toka::Type::fromString(Sh->Name);
    } else {
      return toka::Type::fromString(Sh->Name);
    }
  }

  // Generic function/extern matching is this Stage-1 ordinary-parameter
  // slice. Static calls were handled above; callable and indirect routes
  // returned through their dedicated paths and remain outside this slice.
  const bool stage1OrdinaryParameterRoute = Fn || Ext;
  funcType =
      std::make_shared<toka::FunctionType>(ParamTypes, ReturnType, IsVariadic);

  auto recordEarlyDirectReceipts = [&]() {
    if (!SemanticEvidence::isCallTransferShadowEnabled())
      return;
    for (size_t index = 0;
         index < Call->Args.size() && index < ParamTypes.size(); ++index) {
      const auto argumentType =
          stage0CallEntrySnapshot &&
                  index < stage0CallEntrySnapshot->ArgumentTypes.size()
              ? stage0CallEntrySnapshot->ArgumentTypes[index]
              : queryShadowCallArgumentType(Call->Args[index].get(),
                                            ParamTypes[index]);
      const bool formalCeded =
          (Fn && index < Fn->Args.size() && Fn->Args[index].IsCeded) ||
          (Ext && index < Ext->Args.size() && Ext->Args[index].IsCeded);
      const bool formalInit =
          Fn && index < Fn->Args.size() && Fn->Args[index].IsInit;
      const bool cedeExempt =
          formalCeded && (canImplicitlyPassToCede(argumentType) ||
                          canPreserveBareSignatureCede(argumentType));
      const std::string parameter =
          Fn && index < Fn->Args.size()
              ? Fn->Args[index].Name
              : (Ext && index < Ext->Args.size()
                     ? Ext->Args[index].Name
                     : "arg" + std::to_string(index + 1));
      const SourceLocation parameterLoc =
          Fn && index < Fn->Args.size()
              ? Fn->Args[index].Loc
              : (Ext && index < Ext->Args.size() ? Ext->Args[index].Loc
                                                 : SourceLocation{});
      recordShadowCallTransfer(
          Call, Call->ShadowArgumentTransfers, static_cast<unsigned>(index + 1),
          static_cast<unsigned>(index + 1), Call->Args[index].get(),
          argumentType, ParamTypes[index], formalCeded, formalInit,
          Call->isInitArgument(index), true, cedeExempt,
          Ext ? CallTransferRoute::Extern : CallTransferRoute::Ordinary,
          CallName, parameter, parameterLoc,
          Fn && Fn->Effect == EffectKind::Async,
          classifyShadowExecutionBoundary(Fn),
          Fn && index < Fn->Args.size()
              ? buildStage0FormalDeclarationFacts(&Fn->Args[index])
              : (Ext && index < Ext->Args.size()
                     ? buildStage0FormalDeclarationFacts(&Ext->Args[index])
                     : TransferFormalDeclarationFacts{}));
    }
  };

  // 6. Argument Matching and Default Argument Injection
  bool hasFunctionElision = false;
  if (!Call->Args.empty()) {
      if (dynamic_cast<ElisionExpr*>(Call->Args.back().get())) {
          hasFunctionElision = true;
          Call->Args.pop_back();
      }
      // Check for illegal elisions in the middle
      for (const auto &arg : Call->Args) {
          if (dynamic_cast<ElisionExpr*>(arg.get())) {
              error(arg.get(), DiagID::ERR_SEMA_FUNCTION_CALL_ELISION_MUST_STRICTLY_BE_TH);
          }
      }
  }

  size_t providedCount = Call->Args.size();
  size_t paramCount = ParamTypes.size();

  if (hasFunctionElision && providedCount >= paramCount) {
      error(Call, DiagID::ERR_SEMA_ELISION_PROVIDED_BUT_NO_DEFAULT_ARGUMENTS, CallName);
  }

  if (providedCount < paramCount) {
    if (!hasFunctionElision && !IsVariadic) {
        error(Call, DiagID::ERR_SEMA_MISSING_ARGUMENT_IN_FUNCTION_CALL_USE_TO, std::to_string(providedCount + 1), CallName);
    }
    for (size_t i = providedCount; i < paramCount; ++i) {
      std::unique_ptr<Expr> injected = nullptr;
      const ASTNode *defValNode = nullptr;
      if (Fn)
        defValNode = Fn->Args[i].DefaultValue.get();
      else if (Ext)
        defValNode = Ext->Args[i].DefaultValue.get();

      if (defValNode) {
        const Expr *defVal = static_cast<const Expr *>(defValNode);
        if (auto *magic = dynamic_cast<const MagicExpr *>(defVal)) {
          auto fullloc = DiagnosticEngine::SrcMgr->getFullSourceLoc(Call->Loc);
          if (magic->Kind == TokenType::KwFile) {
            injected = std::make_unique<ViewStringExpr>(fullloc.FileName);
          } else if (magic->Kind == TokenType::KwLine) {
            injected = std::make_unique<NumberExpr>(fullloc.Line);
          } else if (magic->Kind == TokenType::KwLoc) {
            // shape SourceLoc(file: str, line: i32)
            std::vector<std::pair<std::string, std::unique_ptr<Expr>>> fields;
            fields.push_back(
                {"file", std::make_unique<ViewStringExpr>(fullloc.FileName)});
            fields.push_back(
                {"line", std::make_unique<NumberExpr>(fullloc.Line)});
            // These are already generated literal AST nodes. Preserve their
            // call-site coordinates just like the enclosing injected value;
            // do not alter their type, value or dependency classification.
            for (auto &field : fields) field.second->Loc = Call->Loc;
            injected = std::make_unique<InitStructExpr>("SourceLoc",
                                                        std::move(fields));
          }
          if (injected)
            injected->Loc = Call->Loc;
        } else {
          injected = std::unique_ptr<Expr>(
              static_cast<Expr *>(defVal->clone().release()));
        }
      }

      if (injected) {
        Call->Args.push_back(std::move(injected));
      } else {
        if (!IsVariadic) {
          recordExplicitCedeStage0DirectTransaction(
              Call, CallName, Fn, Ext, ParamTypes,
              stage0CallEntrySnapshot ? &*stage0CallEntrySnapshot : nullptr,
              false);
          recordEarlyDirectReceipts();
          error(Call, DiagID::ERR_SEMA_ARGUMENT_COUNT_MISMATCH_FOR_EXPECTED_GOT, CallName, std::to_string(paramCount), std::to_string(providedCount));
          markExplicitCedeStage0RouteValidationComplete(Call);
          return ReturnType;
        }
      }
    }
  } else if (!IsVariadic && providedCount > paramCount) {
    recordExplicitCedeStage0DirectTransaction(
        Call, CallName, Fn, Ext, ParamTypes,
        stage0CallEntrySnapshot ? &*stage0CallEntrySnapshot : nullptr, false);
    recordEarlyDirectReceipts();
    error(Call, DiagID::ERR_SEMA_ARGUMENT_COUNT_MISMATCH_FOR_EXPECTED_GOT, CallName, std::to_string(paramCount), std::to_string(providedCount));
    markExplicitCedeStage0RouteValidationComplete(Call);
    return ReturnType;
  }

  std::vector<CallArgPALFact> callArgPALFacts;
  std::vector<SymbolInfo *> completedInitPlaces;
  bool signatureDrivenDirectSlice = false;
  bool signatureDrivenExternSlice = false;
  bool signatureFormalsEligible = Fn && Fn->Args.size() == ParamTypes.size();
  if (signatureFormalsEligible) {
    for (size_t index = 0; index < Fn->Args.size(); ++index) {
      const auto &arg = Fn->Args[index];
      const auto &type = ParamTypes[index];
      const bool consumingCallable =
          arg.IsCeded && type && (type->isFunction() || type->isDynFn());
      if (arg.DefaultValue || arg.IsInit || arg.IsRebindable ||
          (arg.IsValueMutable && !consumingCallable)) {
        signatureFormalsEligible = false;
        break;
      }
    }
  }
  if (m_EnableSignatureDrivenCallCede && Fn && !Ext &&
      !Call->Args.empty() && Call->Args.size() == Fn->Args.size() &&
      providedCount == Call->Args.size() && !Fn->IsVariadic &&
      (Fn->Effect == EffectKind::None || Fn->Effect == EffectKind::Async) &&
      !Fn->ResolvedOutcomeTransition &&
      Fn->LifeDependencies.empty() && Fn->MemberDependencies.empty() &&
      signatureFormalsEligible &&
      std::none_of(Call->Args.begin(), Call->Args.end(),
                   [](const auto &arg) {
                     return dynamic_cast<CedeExpr *>(arg.get()) != nullptr;
                   }) &&
      std::none_of(Call->IsInitArgument.begin(), Call->IsInitArgument.end(),
                   [](bool value) { return value; }) &&
      !m_IsPrecomputingCaptures &&
      m_D3SpeculativeCallDepth == 0 && CurrentModule &&
      !CurrentModule->IsInterface)
    signatureDrivenDirectSlice = true;
  bool signatureExternFormalsEligible = Ext && !Ext->Args.empty();
  if (signatureExternFormalsEligible) {
    for (const auto &formal : Ext->Args) {
      if (formal.DefaultValue || formal.IsRebindable || formal.IsValueMutable) {
        signatureExternFormalsEligible = false;
        break;
      }
    }
  }
  if (m_EnableSignatureDrivenCallCede && Ext && !Fn &&
      Call->Args.size() == Ext->Args.size() &&
      providedCount == Call->Args.size() && !Ext->IsVariadic &&
      Ext->Effect == EffectKind::None && signatureExternFormalsEligible &&
      std::none_of(Call->Args.begin(), Call->Args.end(),
                   [](const auto &argument) {
                     return dynamic_cast<CedeExpr *>(argument.get()) != nullptr;
                   }) &&
      std::none_of(Call->IsInitArgument.begin(), Call->IsInitArgument.end(),
                   [](bool value) { return value; }) &&
      !m_IsPrecomputingCaptures &&
      m_D3SpeculativeCallDepth == 0 && CurrentModule &&
      !CurrentModule->IsInterface)
    signatureDrivenExternSlice = true;
  struct PendingSignatureCede {
    size_t ArgumentIndex = 0;
    std::shared_ptr<Type> ArgumentType;
    std::shared_ptr<Type> FormalType;
  };
  std::vector<PendingSignatureCede> pendingSignatureCedes;
  std::vector<bool> plannedSignatureCede(Call->Args.size(), false);
  const size_t signatureCedeDiagnosticStart =
      DiagnosticEngine::records().size();
  auto isOwningClosureArgument = [&](Expr *argument) {
    Expr *source = d3UnwrapSourceExpr(argument);
    auto *variable = d3WholePlaceVariable(source);
    if (!variable)
      return false;
    SymbolInfo *info = nullptr;
    std::string actualName = variable->Name;
    if (!CurrentScope->findVariableWithDeref(variable->Name, info, actualName) ||
        !info || !info->TypeObj ||
        (!info->TypeObj->isFunction() && !info->TypeObj->isDynFn()))
      return false;
    auto captureRequiresMove = [&](const std::string &captureName) {
      SymbolInfo *captureInfo = nullptr;
      std::string actualCaptureName = captureName;
      if (!CurrentScope->findVariableWithDeref(
              captureName, captureInfo, actualCaptureName) ||
          !captureInfo || !captureInfo->TypeObj)
        return true;
      return lookupD3CopyProof(captureInfo->TypeObj) !=
             D3CopyProof::ProvenCopy;
    };
    if (info->HasClosureBoundarySummary &&
        std::any_of(info->ClosureExplicitCaptures.begin(),
                    info->ClosureExplicitCaptures.end(),
                    captureRequiresMove))
      return true;
    auto *declaration =
        info->ASTPtr
            ? dynamic_cast<VariableDecl *>(static_cast<ASTNode *>(info->ASTPtr))
            : nullptr;
    Expr *initializer = declaration ? declaration->Init.get() : nullptr;
    while (auto *cast = dynamic_cast<CastExpr *>(initializer))
      initializer = cast->Expression.get();
    auto *closure = dynamic_cast<ClosureExpr *>(initializer);
    return closure && closure->HasBoundaryCaptureSummary &&
           std::any_of(closure->ExplicitCaptures.begin(),
                       closure->ExplicitCaptures.end(),
                       [&](const auto &capture) {
                         return captureRequiresMove(
                             Type::stripMorphology(capture.Name));
                       });
  };
  auto isReadOnlyBorrowViewArgument = [&](Expr *expr) -> bool {
    if (!expr)
      return false;
    while (auto *cast = dynamic_cast<CastExpr *>(expr))
      expr = cast->Expression.get();
    if (auto *var = dynamic_cast<VariableExpr *>(expr)) {
      SymbolInfo *info = nullptr;
      std::string actualName = var->Name;
      if (CurrentScope->findVariableWithDeref(var->Name, info, actualName)) {
        return info && info->IsReference() && !info->IsDeclaredMutable;
      }
    }
    if (auto *member = dynamic_cast<MemberExpr *>(expr)) {
      std::string raw = member->Member;
      return raw.find('&') != std::string::npos &&
             raw.find('#') == std::string::npos;
    }
    if (auto *unary = dynamic_cast<UnaryExpr *>(expr)) {
      if (unary->Op == TokenType::Ampersand && !unary->IsValueMutable)
        return true;
    }
    if (auto *addr = dynamic_cast<AddressOfExpr *>(expr)) {
      (void)addr;
      return true;
    }
    return false;
  };

  auto diagnosticTypeName = [&](const std::shared_ptr<toka::Type> &type) {
    if (!type)
      return std::string("unknown");
    auto shape = std::dynamic_pointer_cast<ShapeType>(type->getSoulType());
    if (!shape || !shape->Decl ||
        shape->Decl->CodegenName == shape->Decl->Name)
      return type->toString();
    auto owner = DeclarationLexicalScopes.find(shape->Decl);
    if (owner == DeclarationLexicalScopes.end() || !owner->second)
      return type->toString();
    return owner->second->Name + "::" + type->toString();
  };

  std::optional<D3CallObservationInput> d3ObservationInput;
  std::optional<D3ObservationScope> d3ObservationScope;
  D3ObservationSentinel d3PreCaptureBefore;
  bool d3PreCaptureUnchanged = false;
  std::vector<std::string> d3PreCaptureDifferences;
  size_t d3DiagnosticStart = 0;
  std::shared_ptr<toka::Type> d3LegacyArgumentType;
  bool d3LegacyTypeMismatch = false;

  if (m_D3ObservationSession) {
    std::optional<D3GateExclusionReason> gateExclusion;
    if (m_D3ObservationSession->hasActiveObservation()) {
      gateExclusion = D3GateExclusionReason::NestedObservationContext;
    } else if (m_IsPrecomputingCaptures) {
      gateExclusion = D3GateExclusionReason::NonFinalSemanticTraversal;
    } else if (m_D3SpeculativeCallDepth != 0) {
      gateExclusion =
          D3GateExclusionReason::CandidateProbeOrSpeculativeContext;
    } else if (!Fn || Ext || !Fn->Loc.isValid()) {
      gateExclusion = D3GateExclusionReason::WrongRoute;
    } else if (d3CandidateProbeObserved ||
               std::any_of(precheckedArgTypes.begin(), precheckedArgTypes.end(),
                           [](const auto &type) { return type != nullptr; })) {
      gateExclusion =
          D3GateExclusionReason::CandidateProbeOrSpeculativeContext;
    } else {
      auto owner = DeclarationLexicalScopes.find(Fn);
      ModuleScope *lexical = lexicalModuleForCall();
      FunctionDecl *overloadIdentity = Fn->TemplateOrigin
                                           ? Fn->TemplateOrigin
                                           : Fn;
      bool hasMultipleOverloads = false;
      if (owner != DeclarationLexicalScopes.end() && owner->second) {
        auto overloads =
            owner->second->FunctionOverloads.find(overloadIdentity->Name);
        hasMultipleOverloads =
            overloads != owner->second->FunctionOverloads.end() &&
            overloads->second.size() != 1;
      }
      if (hasMultipleOverloads) {
        gateExclusion =
            D3GateExclusionReason::CandidateProbeOrSpeculativeContext;
      } else if (owner == DeclarationLexicalScopes.end() || !owner->second ||
          owner->second != lexical || !CurrentModule ||
          CurrentModule->IsInterface) {
        gateExclusion = D3GateExclusionReason::NonSameLexical;
      } else {
        D3SourceLocation gateLocation = makeD3SourceLocation(Call->Loc);
        std::string gateIdentity =
            gateLocation.File + ":" + std::to_string(gateLocation.Line) +
            ":" + std::to_string(gateLocation.Column) + ":" + CallName;
        if (!m_D3ObservationSession->claimFinalTraversal(
                std::move(gateIdentity)))
          gateExclusion = D3GateExclusionReason::NonFinalSemanticTraversal;
      }
    }

    if (gateExclusion) {
      m_D3ObservationSession->noteGateExclusion(*gateExclusion);
    } else {
      Expr *actual = Call->Args.empty() ? nullptr : Call->Args.front().get();
      d3PreCaptureBefore = captureD3ObservationSentinel(Call, actual);

      D3CallObservationInput input;
      auto callLocation = makeD3SourceLocation(Call->Loc);
      auto functionLocation = makeD3SourceLocation(Fn->Loc);
      auto witness = [](const D3SourceLocation &location,
                        const std::string &name) {
        return std::to_string(location.Line) + ":" +
               std::to_string(location.Column) + ":" + name;
      };
      input.Pre.IdentityOrigin = callLocation.File;
      input.Pre.CallWitness = witness(callLocation, CallName);
      input.Pre.CalleeWitness = witness(functionLocation, Fn->Name);
      if (CurrentFunction) {
        input.Pre.CallerBindingOwnerWitness = witness(
            makeD3SourceLocation(CurrentFunction->Loc), CurrentFunction->Name);
      }
      input.Pre.CalleeName = Fn->Name;
      input.Pre.CallLocation = callLocation;
      input.Pre.MultipleArguments =
          Call->Args.size() != 1 || Fn->Args.size() != 1;
      input.Pre.Generic = Fn->TemplateOrigin || !Fn->GenericParams.empty() ||
                          !Call->GenericArgs.empty();
      input.Pre.VariadicOrDefault = Fn->IsVariadic;
      for (const auto &formal : Fn->Args)
        input.Pre.VariadicOrDefault =
            input.Pre.VariadicOrDefault || formal.DefaultValue != nullptr;
      input.Pre.VariadicOrDefault =
          input.Pre.VariadicOrDefault || providedCount != Call->Args.size();
      input.Pre.InitOrOutcome = Fn->ResolvedOutcomeTransition.has_value();
      input.Pre.AsyncOrExecutionBoundary =
          Fn->Effect != EffectKind::None || Call == m_StartBoundaryRoot ||
          classifyShadowExecutionBoundary(Fn) != CallExecutionBoundary::None;
      input.Pre.ReturnDependencyOrRegionEscape =
          !Fn->LifeDependencies.empty() || !Fn->MemberDependencies.empty();

      if (!Fn->Args.empty()) {
        const auto &formal = Fn->Args.front();
        auto formalLocation = makeD3SourceLocation(formal.Loc);
        input.Pre.FormalWitness = witness(formalLocation, formal.Name);
        input.Pre.DestinationWitness = "formal:1:" + formal.Name;
        input.Pre.FormalName = formal.Name;
        input.Pre.FormalType = !ParamTypes.empty() && ParamTypes.front()
                                   ? ParamTypes.front()->canonicalIdentity()
                                   : formal.Type;
        input.Pre.FormalLocation = formalLocation;
        input.Pre.FormalCeded = formal.IsCeded;
        input.Pre.InitOrOutcome =
            input.Pre.InitOrOutcome || formal.IsInit ||
            (!Call->Args.empty() && Call->isInitArgument(0));
      }

      input.Pre.ExplicitCede = dynamic_cast<CedeExpr *>(actual) != nullptr;
      Expr *source = d3UnwrapSourceExpr(actual);
      input.Pre.SourceSpelling = source ? source->toString() : "<none>";
      if (auto *variable = d3WholePlaceVariable(source)) {
        input.Pre.ActualCategory = D3ActualCategory::WholePlace;
        SymbolInfo *info = nullptr;
        Scope *sourceScope = nullptr;
        std::string actualName = variable->Name;
        if (CurrentScope->findVariableWithDerefScope(
                variable->Name, info, actualName, sourceScope) &&
            info) {
          auto declarationLocation = makeD3SourceLocation(info->DeclLoc);
          input.Pre.SourceWitness =
              witness(declarationLocation, actualName);
          input.Pre.SourcePlaceAlias = info->IsPlaceAlias;
          input.Pre.SourceIsLocalPlace =
              info->IsDeclaredVariable && sourceScope && sourceScope->Depth > 0;
        }
      } else if (dynamic_cast<MemberExpr *>(source) ||
                 dynamic_cast<ArrayIndexExpr *>(source) ||
                 dynamic_cast<DereferenceExpr *>(source)) {
        input.Pre.ActualCategory = D3ActualCategory::Projection;
        input.Pre.SourceWitness = "projection:" + input.Pre.SourceSpelling;
      } else if (source) {
        input.Pre.ActualCategory = D3ActualCategory::WholeTemporary;
        auto sourceLocation = makeD3SourceLocation(source->Loc);
        input.Pre.SourceWitness =
            "temporary:" + witness(sourceLocation, source->toString());
      }
      input.Pre.SourceStateBefore =
          d3PreCaptureBefore.SourcePlaceState;
      input.Pre.PALStateBefore = d3PreCaptureBefore.PALState;
      input.Pre.CoreFactsComplete =
          !input.Pre.IdentityOrigin.empty() && !input.Pre.CallWitness.empty() &&
          !input.Pre.CalleeWitness.empty() &&
          (input.Pre.MultipleArguments ||
           (!input.Pre.FormalWitness.empty() &&
            !input.Pre.SourceWitness.empty() &&
            !input.Pre.CallerBindingOwnerWitness.empty()));

      D3ObservationSentinel d3PreCaptureAfter =
          captureD3ObservationSentinel(Call, actual);
      d3PreCaptureDifferences = differingD3SentinelFields(
          d3PreCaptureBefore, d3PreCaptureAfter);
      d3PreCaptureUnchanged = d3PreCaptureDifferences.empty();
      d3ObservationInput = std::move(input);
      d3DiagnosticStart = d3CallDiagnosticStart;
      d3ObservationScope.emplace(m_D3ObservationSession);
    }
  }

  std::vector<bool> formalCeded(Call->Args.size(), false);
  std::vector<std::string> formalNames(Call->Args.size());
  for (size_t index = 0; index < Call->Args.size(); ++index) {
    if (Fn && index < Fn->Args.size()) {
      formalCeded[index] = Fn->Args[index].IsCeded;
      formalNames[index] = Fn->Args[index].Name;
    } else if (Ext && index < Ext->Args.size()) {
      formalCeded[index] = Ext->Args[index].IsCeded;
      formalNames[index] = Ext->Args[index].Name;
    }
  }
  if (SemanticEvidence::isCallTransferShadowEnabled()) {
    recordExplicitCedeStage0DirectTransaction(
        Call, CallName, Fn, Ext, ParamTypes,
        stage0CallEntrySnapshot ? &*stage0CallEntrySnapshot : nullptr,
        ((Fn && !Fn->IsVariadic) || (Ext && !Ext->IsVariadic)) &&
            Call->Args.size() == ParamTypes.size());
  }

  if (!preflightExplicitCallCedeAliases(Call->Args, formalCeded, formalNames)) {
    recordEarlyDirectReceipts();
    markExplicitCedeStage0RouteValidationComplete(Call);
    return ReturnType;
  }

  std::vector<std::optional<std::set<AccessPath>>> checkedDirectSources(
      Call->Args.size());
  for (size_t i = 0; i < Call->Args.size(); ++i) {
    if (m_AuthorityFactsSession)
      observeAuthorityFacts(Call->Args[i].get());
    if (i == 0 && m_D4ProbeAuditSession)
      m_D4ProbeAuditSession->noteFinalLegacyCheck(Call);
    Call->Args[i] = foldGenericConstant(std::move(Call->Args[i])); // [FIX]

    auto paramType = (i < ParamTypes.size()) ? ParamTypes[i] : nullptr;
    const bool isInitParam = Fn && i < Fn->Args.size() && Fn->Args[i].IsInit;
    const bool isInitArgument = Call->isInitArgument(i);
    const bool expectedCedeTransfer =
        (Fn && i < Fn->Args.size() && Fn->Args[i].IsCeded) ||
        (Ext && i < Ext->Args.size() && Ext->Args[i].IsCeded);

    // [NEW] Top-Down Closure Type Injection
    if (paramType) {
       auto canonicalParam = resolveType(paramType, false);
       if (canonicalParam &&
           (canonicalParam->typeKind == toka::Type::Function ||
            canonicalParam->typeKind == toka::Type::DynFn)) {
          if (auto clo = dynamic_cast<ClosureExpr*>(Call->Args[i].get())) {
             std::vector<std::shared_ptr<Type>> injectedParameters;
             std::shared_ptr<Type> injectedReturn;
             if (canonicalParam->isDynFn()) {
               auto fnTy = std::static_pointer_cast<toka::DynFnType>(canonicalParam);
               injectedParameters = fnTy->ParamTypes;
               injectedReturn = fnTy->ReturnType;
             } else {
               auto fnTy = std::static_pointer_cast<toka::FunctionType>(canonicalParam);
               injectedParameters = fnTy->ParamTypes;
               injectedReturn = fnTy->ReturnType;
             }
             clo->InjectedParamTypes = std::move(injectedParameters);
             if ((clo->ReturnType.empty() || clo->ReturnType == "unknown") && injectedReturn) {
                 clo->ReturnType = injectedReturn->toString();
             }
          }
       }
    }

    std::optional<SemanticEvidence::CallTransferJournalCheckpoint>
        descendantJournal;
    if (rollbackInvalidSpecializationDescendants)
      descendantJournal = SemanticEvidence::checkpointCallTransferJournal();

    std::shared_ptr<toka::Type> argType;
    if (isInitParam && isInitArgument) {
      auto *place = dynamic_cast<VariableExpr *>(Call->Args[i].get());
      SymbolInfo *placeInfo = nullptr;
      const bool isWholePlainLocal =
          place && !place->IsRawPointer && !place->IsUnique &&
          !place->IsShared && !place->IsValueMutable &&
          !place->IsValueBlocked &&
          CurrentScope->findSymbol(place->Name, placeInfo) && placeInfo &&
          placeInfo->IsDeclaredVariable && !placeInfo->IsDeclaredMutable &&
          hasExactlyPlaceState(placeInfo->placeFact(), PlaceState::Never);
      if (!isWholePlainLocal) {
        error(Call->Args[i].get(), DiagID::ERR_INIT_ARGUMENT_INVALID,
              Fn->Args[i].Name);
        argType = toka::Type::fromString("unknown");
      } else {
        argType = placeInfo->TypeObj;
        Call->Args[i]->ResolvedType = argType;
        placeInfo->HasBeenUsed = true;
        completedInitPlaces.push_back(placeInfo);
      }
    } else {
      if (isInitParam && !isInitArgument)
        error(Call->Args[i].get(), DiagID::ERR_INIT_ARGUMENT_REQUIRED,
              Fn->Args[i].Name);
      if (!isInitParam && isInitArgument) {
        const std::string parameter =
            Fn && i < Fn->Args.size() ? Fn->Args[i].Name :
            (Ext && i < Ext->Args.size() ? Ext->Args[i].Name : "<none>");
        error(Call->Args[i].get(), DiagID::ERR_INIT_ARGUMENT_UNEXPECTED,
              std::to_string(i + 1), parameter);
      }
      const bool oldExpectedCedeTransfer = m_ExpectedCedeTransfer;
      m_ExpectedCedeTransfer = expectedCedeTransfer;
      bool oldAllowPermissionSuffix = m_AllowPermissionSuffix;
      m_AllowPermissionSuffix =
          hasExplicitCallArgumentWriteSigil(Call->Args[i].get());
      const bool declaredUniqueCapture =
          (Fn && i < Fn->Args.size() && Fn->Args[i].IsUnique) ||
          (Ext && i < Ext->Args.size() && Ext->Args[i].IsUnique);
      argType = i < precheckedArgTypes.size() && precheckedArgTypes[i]
                    ? precheckedArgTypes[i]
                    : checkArgumentWithHandleCapture(
                          Call->Args[i].get(), paramType,
                          declaredUniqueCapture, expectedCedeTransfer);
      m_AllowPermissionSuffix = oldAllowPermissionSuffix;
      m_ExpectedCedeTransfer = oldExpectedCedeTransfer;
    }
    if (descendantJournal)
      SemanticEvidence::rollbackCallTransferJournal(*descendantJournal);
    projectOwnedStringView(Call->Args[i], argType, paramType);
    if (directHasExternalRoute)
      checkedDirectSources[i] =
          externalValueDependencies(Call->Args[i].get());
    if (d3ObservationInput && i == 0)
      d3LegacyArgumentType = argType;

    // Bounded RC9 activation slice. A single argument can commit immediately;
    // multi-argument calls first collect pure qualifications and commit only
    // after every argument and cross-argument PAL relation succeeds.
    if (signatureDrivenDirectSlice && i < Fn->Args.size() &&
        Fn->Args[i].IsCeded) {
      if (Call->Args.size() == 1) {
        elaborateSignatureDrivenCedeArgument(Call->Args[i], argType, paramType,
                                             true, true);
      } else if (elaborateSignatureDrivenCedeArgument(Call->Args[i], argType,
                                                      paramType, false, true)) {
        plannedSignatureCede[i] = true;
        pendingSignatureCedes.push_back({i, argType, paramType});
      }
    }
    if (signatureDrivenExternSlice && i < Ext->Args.size() &&
        Ext->Args[i].IsCeded) {
      if (Call->Args.size() == 1) {
        elaborateSignatureDrivenCedeArgument(Call->Args[i], argType, paramType,
                                             true, true);
      } else if (elaborateSignatureDrivenCedeArgument(Call->Args[i], argType,
                                                      paramType, false, true)) {
        plannedSignatureCede[i] = true;
        pendingSignatureCedes.push_back({i, argType, paramType});
      }
    }

    if (isOwnedStateThreadCalleeName(OriginalName) && i == 1) {
      ClosureExpr *entryClosure = findClosureExpr(Call->Args[i].get());
      if (entryClosure) {
        for (const auto &capture : entryClosure->ExplicitCaptures) {
          DiagnosticEngine::report(
              getLoc(Call->Args[i].get()),
              DiagID::ERR_SEMA_OWNED_THREAD_ENTRY_CAPTURE,
              Type::stripMorphology(capture.Name));
          HasError = true;
        }
        for (const auto &capture : entryClosure->ImplicitCaptures) {
          DiagnosticEngine::report(
              getLoc(Call->Args[i].get()),
              DiagID::ERR_SEMA_OWNED_THREAD_ENTRY_CAPTURE, capture);
          HasError = true;
        }
      } else if (auto *entryVariable =
                     findVariableExpr(Call->Args[i].get())) {
        SymbolInfo *entryInfo = nullptr;
        std::string actualName;
        if (!CurrentScope->findVariableWithDeref(
                entryVariable->Name, entryInfo, actualName) || !entryInfo ||
            !entryInfo->HasClosureBoundarySummary) {
          DiagnosticEngine::report(
              getLoc(Call->Args[i].get()),
              DiagID::ERR_SEMA_EXEC_BOUNDARY_UNKNOWN_CLOSURE,
              entryVariable->Name, OriginalName);
          HasError = true;
        } else {
          for (const auto &capture : entryInfo->ClosureExplicitCaptures) {
            DiagnosticEngine::report(
                getLoc(Call->Args[i].get()),
                DiagID::ERR_SEMA_OWNED_THREAD_ENTRY_CAPTURE, capture);
            HasError = true;
          }
          for (const auto &capture : entryInfo->ClosureImplicitCaptures) {
            DiagnosticEngine::report(
                getLoc(Call->Args[i].get()),
                DiagID::ERR_SEMA_OWNED_THREAD_ENTRY_CAPTURE, capture);
            HasError = true;
          }
        }
      } else {
        DiagnosticEngine::report(
            getLoc(Call->Args[i].get()),
            DiagID::ERR_SEMA_EXEC_BOUNDARY_UNKNOWN_CLOSURE,
            "owned thread entry", OriginalName);
        HasError = true;
      }
    }

    if (isExecutionBoundaryCalleeName(OriginalName)) {
      auto reportSummary = [&](ASTNode *Node, const std::string &valueName,
                               bool hasSummary,
                               const std::set<std::string> &implicit,
                               const std::set<std::string> &nonSend,
                               const std::set<std::string> &copyNonSync) {
        // A closure can cross a detached execution boundary only when the
        // compiler has retained its capture facts.  Accepting an opaque
        // function value here would recreate the original binding bypass.
        if (!hasSummary) {
          DiagnosticEngine::report(
              Node->Loc, DiagID::ERR_SEMA_EXEC_BOUNDARY_UNKNOWN_CLOSURE,
              valueName, OriginalName);
          HasError = true;
          return;
        }
        for (const auto &name : implicit) {
          DiagnosticEngine::report(
              Node->Loc, DiagID::ERR_SEMA_EXEC_BOUNDARY_IMPLICIT_CAPTURE,
              OriginalName, name, name, name);
          HasError = true;
          recordDecision(Node, SemanticRuleID::AsyncCapture001,
                         SemanticOperation::ExecutionBoundaryCapture,
                         SemanticDecision::Reject,
                         SemanticReason::ImplicitBoundaryCapture, name,
                         OriginalName, findPathDeclaration(name));
        }
        for (const auto &name : nonSend) {
          DiagnosticEngine::report(
              Node->Loc, DiagID::ERR_SEMA_EXEC_BOUNDARY_NON_SEND_CAPTURE,
              OriginalName, name);
          HasError = true;
        }
        for (const auto &name : copyNonSync) {
          DiagnosticEngine::report(
              Node->Loc, DiagID::ERR_SEMA_EXEC_BOUNDARY_COPY_NON_SYNC_CAPTURE,
              OriginalName, name);
          HasError = true;
        }
      };

      if (auto *Clo = findClosureExpr(Call->Args[i].get())) {
        std::set<std::string> implicit(Clo->BoundaryImplicitCaptures.begin(),
                                       Clo->BoundaryImplicitCaptures.end());
        std::set<std::string> nonSend(Clo->BoundaryNonSendCaptures.begin(),
                                      Clo->BoundaryNonSendCaptures.end());
        std::set<std::string> copyNonSync(
            Clo->BoundaryNonSyncCopyCaptures.begin(),
            Clo->BoundaryNonSyncCopyCaptures.end());
        reportSummary(Clo, "closure", Clo->HasBoundaryCaptureSummary,
                      implicit, nonSend, copyNonSync);
      } else if (auto *Var = findVariableExpr(Call->Args[i].get())) {
        SymbolInfo *Info = nullptr;
        std::string actualName;
        if (CurrentScope->findVariableWithDeref(Var->Name, Info, actualName) &&
            Info) {
          reportSummary(Var, Var->Name, Info->HasClosureBoundarySummary,
                        Info->ClosureImplicitCaptures,
                        Info->ClosureNonSendCaptures,
                        Info->ClosureNonSyncCopyCaptures);
        } else {
          const std::set<std::string> none;
          reportSummary(Var, Var->Name, false, none, none, none);
        }
      } else {
        const std::set<std::string> none;
        reportSummary(Call->Args[i].get(), "closure expression", false, none,
                      none, none);
      }
    }
    
    if (paramType && paramType->IsWritable) {
      Expr *argExpr = Call->Args[i].get();
      while (auto *un = dynamic_cast<UnaryExpr *>(argExpr)) {
        argExpr = un->RHS.get();
      }
      if (auto *VE = dynamic_cast<VariableExpr *>(argExpr)) {
        std::string actualName = VE->Name;
        SymbolInfo *InfoPtr = nullptr;
        if (CurrentScope->findVariableWithDeref(VE->Name, InfoPtr, actualName)) {
          InfoPtr->HasBeenMutated = true;
        }
      }
    }
    
    bool paramIsHatted = false;
    bool paramIsRebindable = false;
    bool paramIsValueMutable = false;
    const bool abstractWholeFormal =
        Fn && i < Fn->Args.size() && Fn->Args[i].IsAbstractWholeValue;

    // [NEW] Enforce explicit cede for normal function calls
    bool isCededParam = false;
    SourceLocation cedeParamLoc;
    if (Fn && i < Fn->Args.size()) {
        isCededParam = Fn->Args[i].IsCeded;
        paramIsHatted = Fn->Args[i].IsRawPointer || Fn->Args[i].IsUnique ||
                        Fn->Args[i].IsShared || Fn->Args[i].IsReference;
        paramIsRebindable = Fn->Args[i].IsRebindable;
        paramIsValueMutable = Fn->Args[i].IsValueMutable;
        cedeParamLoc = Fn->Args[i].Loc;
    } else if (Ext && i < Ext->Args.size()) {
        isCededParam = Ext->Args[i].IsCeded;
        paramIsHatted = Ext->Args[i].IsRawPointer || Ext->Args[i].IsUnique ||
                        Ext->Args[i].IsShared || Ext->Args[i].IsReference;
        paramIsRebindable = Ext->Args[i].IsRebindable;
        paramIsValueMutable = Ext->Args[i].IsValueMutable;
        cedeParamLoc = Ext->Args[i].Loc;
    }

    // G7: the declaration requests a write to the complete T slot.  For a
    // handle instance this is H, never a request to write its pointee.
    if (abstractWholeFormal && paramType &&
        (paramType->isPointer() || paramType->isSmartPointer() ||
         paramType->isReference())) {
      paramIsHatted = true;
      paramIsRebindable = paramIsValueMutable;
      paramIsValueMutable = false;
    }

    // Callable values have no FunctionDecl/ExternDecl metadata at this point,
    // so recover the same two requirements from their physical parameter type.
    if (!Fn && !Ext && paramType) {
      paramIsHatted = paramType->isPointer() || paramType->isSmartPointer() ||
                       paramType->isReference();
      if (paramIsHatted) {
        paramIsRebindable = paramType->IsWritable;
        auto pointee = paramType->getPointeeType();
        while (pointee && (pointee->isPointer() || pointee->isSmartPointer() ||
                           pointee->isReference()))
          pointee = pointee->getPointeeType();
        paramIsValueMutable = pointee && pointee->IsWritable;
      } else {
        paramIsValueMutable = paramType->IsWritable;
      }
    }

    // Type compatibility is intentionally permissive for value construction
    // (for example, `auto x# = 1`).  It is not an authority check for a
    // mutable call parameter.  Callee requirements must be a subset of the
    // caller path's declared capabilities.
    bool isCallerCeded =
        dynamic_cast<CedeExpr *>(Call->Args[i].get()) != nullptr ||
        (i < plannedSignatureCede.size() && plannedSignatureCede[i]);
    auto *callerCede =
        dynamic_cast<CedeExpr *>(Call->Args[i].get());
    const bool cedeMovesExistingPlace =
        callerCede && makeAccessPath(callerCede->Value.get());
    if (cedeMovesExistingPlace && !isCededParam) {
      std::string parameter =
          Fn && i < Fn->Args.size()
              ? Fn->Args[i].Name
              : (Ext && i < Ext->Args.size() ? Ext->Args[i].Name
                                             : "arg" + std::to_string(i + 1));
      error(Call->Args[i].get(),
            DiagID::ERR_SEMA_CEDE_ARGUMENT_TO_BORROWED_PARAMETER,
            getPathString(Call->Args[i].get()), parameter);
    }
    if (Fn && (Fn->Effect == EffectKind::Async || isTaskLifetimeCarryingType(Fn->ResolvedReturnType)) && !Fn->Body) {
      Expr *argExpr = Call->Args[i].get();
      std::string targetDep;
      std::string argName = getPathString(argExpr);
      if (argName.empty() && argExpr) {
        if (auto *varExpr = findVariableExpr(argExpr))
          argName = varExpr->Name;
      }
      if (!isCededParam && !isCallerCeded && !argName.empty()) {
        std::string root = extractPathRoot(argName);
        SymbolInfo *info = nullptr;
        Scope *owner = nullptr;
        std::string actualName = root;
        if (CurrentScope &&
            CurrentScope->findVariableWithDerefScope(root, info, actualName, owner) &&
            info && owner && owner->Depth > 0 &&
            (info->IsDeclaredVariable || info->IsFunctionParameter)) {
          bool isScalar = info->TypeObj &&
              (info->TypeObj->isInteger() || info->TypeObj->isFloatingPoint() ||
               info->TypeObj->isBoolean() || info->TypeObj->isUnit() || info->TypeObj->isVoid());
          bool isPureTask = info->TypeObj &&
              (info->TypeObj->getSoulName().rfind("TaskHandle", 0) == 0 ||
               isTaskScopeType(info->TypeObj) ||
               taskResultType(info->TypeObj) != nullptr);
          if (!isScalar && !isPureTask) {
            targetDep = argName;
          }
        }
      }
      if (targetDep.empty() && argExpr) {
        std::set<std::string> deps;
        bool hasUnknownSource = false;
        collectConsumingExpressionDependencies(
            argExpr, deps, hasUnknownSource, isCededParam || isCallerCeded);
        for (const auto &d : deps) {
          if (d.empty() || d == "<unknown>")
            continue;
          std::string root = extractPathRoot(d);
          SymbolInfo *info = nullptr;
          Scope *owner = nullptr;
          std::string actualName = root;
          if (CurrentScope &&
              CurrentScope->findVariableWithDerefScope(root, info, actualName, owner) &&
              info && owner && owner->Depth > 0 &&
              (info->IsDeclaredVariable || info->IsFunctionParameter)) {
            targetDep = d;
            break;
          }
        }
      }
      if (!targetDep.empty()) {
        error(Call->Args[i].get(), DiagID::ERR_BORROW_LIFETIME, Fn->Name, targetDep);
        SourceLocation originLoc = findPathDeclaration(targetDep);
        if (originLoc.isValid())
          DiagnosticEngine::report(originLoc, DiagID::NOTE_GENERIC,
                                   "shorter-lived dependency declared here");
        if (directArgumentRollback)
          directArgumentRollback->reject();
        return Type::fromString("unknown");
      }
    }
    if (!checkConsumingArgumentEscape(
            Call->Args[i].get(), paramType, isCededParam, Fn, i, Call->Args, Call)) {
      if (directArgumentRollback)
        directArgumentRollback->reject();
      return Type::fromString("unknown");
    }
    PermissionFlow argFlow = getPermissionFlow(Call->Args[i].get());
    // A cede parameter receives a fresh P root only from a whole independent
    // transfer.  `cede ~view` and every other Shared/raw source still carry
    // their direct payload ceiling into the callee; cede transfers a handle,
    // not referent write authority.
    bool isIndependentCedeTransfer =
        isCededParam && isCallerCeded &&
        argFlow.Kind == PermissionFlowKind::Independent;
    AccessCapability declaredCapability =
        getAccessCapability(Call->Args[i].get(), true);
    AccessCapability argCapability = getAccessCapability(Call->Args[i].get());
    AccessIntent argIntent = getAccessIntent(Call->Args[i].get());
    // A parameter that declares a handle morphology asks the callee to write
    // the pointee payload (`*name: T#`).  That requirement lives on the
    // pointee, not on the binding name, so FunctionDecl::Arg::IsValueMutable
    // alone under-reports it and a read-only raw argument would silently enter
    // a writable payload.  Derive it from the physical parameter type, the way
    // the callable-value recovery above already does.  Keep it separate from
    // paramIsValueMutable: that flag also selects the PAL access class, and
    // escalating every `*name: T#` argument to ExclusivePayloadBorrow would
    // reject aliasing that is legitimate for an out-parameter.
    const bool paramRequiresPayloadWrite =
        paramIsValueMutable ||
        (!abstractWholeFormal && paramIsHatted && paramType && !paramType->isUnknown() &&
         [](const std::shared_ptr<Type> &type) {
           auto pointee = type->getPointeeType();
           while (pointee && (pointee->isPointer() || pointee->isSmartPointer() ||
                              pointee->isReference()))
             pointee = pointee->getPointeeType();
           return pointee && pointee->IsWritable;
         }(paramType));
    bool lacksHandleCapability =
        paramIsHatted && paramIsRebindable &&
        (!declaredCapability.HandleRebindable ||
         !argCapability.HandleRebindable || !argIntent.HandleRebind);
    bool lacksPayloadCapability =
        paramRequiresPayloadWrite && !isIndependentCedeTransfer &&
        (!declaredCapability.PayloadWritable ||
         !argCapability.PayloadWritable || !argIntent.PayloadWrite);
    if (paramIsRebindable || paramRequiresPayloadWrite) {
      const bool requiredHandle = paramIsHatted && paramIsRebindable;
      const bool requiredPayload = paramRequiresPayloadWrite;
      std::string parameter = "arg" + std::to_string(i + 1);
      if (Fn && i < Fn->Args.size())
        parameter = Fn->Args[i].Name;
      else if (Ext && i < Ext->Args.size())
        parameter = Ext->Args[i].Name;
      std::string subject = getPathString(Call->Args[i].get());
      if (subject.empty())
        subject = Call->Args[i]->toString();
      SemanticEvidence::recordCapabilityCall(
          Fn ? Fn->Name : (Ext ? Ext->Name : CallName), parameter, subject,
          declaredCapability.HandleRebindable,
          declaredCapability.PayloadWritable,
          argCapability.HandleRebindable, argCapability.PayloadWritable,
          argIntent.HandleRebind, argIntent.PayloadWrite, requiredHandle,
          requiredPayload, requiredHandle && !lacksHandleCapability,
          requiredPayload && !lacksPayloadCapability,
          isIndependentCedeTransfer, getLoc(Call->Args[i].get()), cedeParamLoc);
    }
    if (lacksHandleCapability || lacksPayloadCapability) {
      error(Call->Args[i].get(),
            DiagID::ERR_SEMA_TYPE_MISMATCH_FOR_ARGUMENT_EXPECTED_GOT,
            std::to_string(i + 1),
            paramType ? diagnosticTypeName(paramType) : "capable argument",
            diagnosticTypeName(argType));
      if (lacksPayloadCapability) {
        DiagnosticEngine::report(
            getLoc(Call->Args[i].get()), DiagID::NOTE_GENERIC,
            "payload-write authority comes from the binding or parameter declaration; a use-site '#' can request it but cannot create it");
      } else {
        DiagnosticEngine::report(
            getLoc(Call->Args[i].get()), DiagID::NOTE_GENERIC,
            "handle-rebind authority comes from the binding or parameter declaration; a use-site '#' can request it but cannot create it");
      }
    }

    {
      std::string paramName =
          Fn && i < Fn->Args.size() ? Fn->Args[i].Name
          : (Ext && i < Ext->Args.size() ? Ext->Args[i].Name : "");
      validateCallArgumentMutSigil(Call->Args[i].get(), paramIsValueMutable,
                                   paramName, cedeParamLoc, Call->Loc, i);
    }

    if (paramIsValueMutable && !lacksPayloadCapability) {
      Expr *argExpr = Call->Args[i].get();
      while (auto *cede = dynamic_cast<CedeExpr *>(argExpr))
        argExpr = cede->Value.get();
      while (auto *un = dynamic_cast<UnaryExpr *>(argExpr))
        argExpr = un->RHS.get();
      if (auto *VE = dynamic_cast<VariableExpr *>(argExpr)) {
        std::string actualName = VE->Name;
        SymbolInfo *InfoPtr = nullptr;
        if (CurrentScope->findVariableWithDeref(VE->Name, InfoPtr,
                                                actualName)) {
          // Passing or transferring a binding to a payload-writable parameter
          // is a mutable use, even when the callee performs that mutation
          // later through a retained owner.
          InfoPtr->HasBeenMutated = true;
        }
      }
    }

    if (isCededParam && isCallerCeded &&
        isMayZeroRawCedeSource(Call->Args[i].get()) &&
        !isMayZeroRawCedeDestination(paramType)) {
      error(Call->Args[i].get(),
            DiagID::ERR_SEMA_CEDE_MAY_ZERO_RAW_REQUIRES_GUARD);
    }
    bool calleeIsAsync =
        (Fn && Fn->Effect == EffectKind::Async) ||
        (Ext && Ext->Effect == EffectKind::Async);
    if (calleeIsAsync) {
      std::string paramName = "arg" + std::to_string(i + 1);
      if (Fn && i < Fn->Args.size())
        paramName = Fn->Args[i].Name;
      else if (Ext && i < Ext->Args.size())
        paramName = Ext->Args[i].Name;
      checkStartBoundaryArgument(Call->Args[i].get(), argType, isCededParam,
                                 isCallerCeded, paramName, cedeParamLoc);
    }
    bool legacyCedeExempt =
        isCededParam &&
        (canImplicitlyPassToCede(argType) ||
         canPreserveBareSignatureCede(argType));
    if (m_EnableStage1ExplicitCallerCede && stage1OrdinaryParameterRoute &&
        isCededParam && !isCallerCeded &&
        isStage1NamedSource(Call->Args[i].get()))
      legacyCedeExempt = false;
    if (isCededParam && isOwningClosureArgument(Call->Args[i].get()))
      legacyCedeExempt = false;
    // This compiler boundary separately qualifies the complete constructed
    // environment. A genuine closure temporary has no source binding to
    // invalidate; wrappers do not turn it into a named-source obligation.
    // Dependency, mode, Send and cleanup checks still run in its producer.
    if (Fn && Fn->PublicThread == PublicThreadKind::Spawn && isCededParam &&
        !isStage1NamedSource(Call->Args[i].get()) && findClosureExpr(Call->Args[i].get()))
      legacyCedeExempt = true;
    bool isCedeParamImplicitlyExempt = false;
    if (isCededParam) {
         bool isCedeExempt = legacyCedeExempt;
         isCedeParamImplicitlyExempt = isCedeExempt && !isCallerCeded;
         if (!isCallerCeded && !isCedeExempt) {
            error(Call->Args[i].get(), DiagID::ERR_SEMA_ARGUMENT_MUST_BE_EXPLICITLY_PASSED_WITH_2);
            if (cedeParamLoc.isValid())
              DiagnosticEngine::report(cedeParamLoc, DiagID::NOTE_GENERIC,
                                       "cede parameter declared here");
         }
         std::string subject = getPathString(Call->Args[i].get());
         recordDecision(
             Call->Args[i].get(), SemanticRuleID::OwnCede001,
             SemanticOperation::CedeObligation,
             (!isCallerCeded && !isCedeExempt) ? SemanticDecision::Reject
                                               : SemanticDecision::Allow,
             (!isCallerCeded && !isCedeExempt)
                 ? SemanticReason::MissingExplicitCede
                 : SemanticReason::CedeConsumed,
             subject, Fn && i < Fn->Args.size() ? Fn->Args[i].Name : subject,
             cedeParamLoc);
         const auto evidenceV2 =
             classifyCedeEvidenceV2(Call->Args[i].get(), argType);
         SemanticEvidence::recordCedeObligation(
             CedeObligationStage::CallerTransfer,
             (!isCallerCeded && !isCedeExempt)
                 ? CedeObligationStatus::Violated
                 : CedeObligationStatus::Fulfilled,
             (!isCallerCeded && !isCedeExempt)
                 ? SemanticReason::MissingExplicitCede
                 : SemanticReason::CedeConsumed,
             subject, Fn && i < Fn->Args.size() ? Fn->Args[i].Name : subject,
             getLoc(Call->Args[i].get()), cedeParamLoc,
             evidenceV2.Spelling, evidenceV2.Transfer, evidenceV2.Source);
    }
    std::string shadowParamName = "arg" + std::to_string(i + 1);
    if (Fn && i < Fn->Args.size())
      shadowParamName = Fn->Args[i].Name;
    else if (Ext && i < Ext->Args.size())
      shadowParamName = Ext->Args[i].Name;
    CallTransferRoute shadowRoute = CallTransferRoute::Callable;
    if (Ext)
      shadowRoute = CallTransferRoute::Extern;
    else if (Fn)
      shadowRoute = CallTransferRoute::Ordinary;
    const bool hasSelectedFormal =
        (Fn && i < Fn->Args.size()) || (Ext && i < Ext->Args.size());
    if (hasSelectedFormal) {
      const bool formalIsInit = Fn && i < Fn->Args.size() && Fn->Args[i].IsInit;
      recordShadowCallTransfer(
          Call, Call->ShadowArgumentTransfers,
          static_cast<unsigned>(i + 1), static_cast<unsigned>(i + 1),
          Call->Args[i].get(), argType, paramType, isCededParam, formalIsInit,
          Call->isInitArgument(i), true, legacyCedeExempt, shadowRoute,
          CallName, shadowParamName, cedeParamLoc, calleeIsAsync,
          classifyShadowExecutionBoundary(Fn),
          Fn && i < Fn->Args.size()
              ? buildStage0FormalDeclarationFacts(&Fn->Args[i])
              : (Ext && i < Ext->Args.size()
                     ? buildStage0FormalDeclarationFacts(&Ext->Args[i])
                     : TransferFormalDeclarationFacts{}));
    }

    if (paramIsValueMutable && !paramIsHatted && !isCededParam &&
        isReadOnlyBorrowViewArgument(Call->Args[i].get())) {
      error(Call->Args[i].get(),
            DiagID::ERR_SEMA_TYPE_MISMATCH_FOR_ARGUMENT_EXPECTED_GOT,
            std::to_string(i + 1),
            paramType ? diagnosticTypeName(paramType) : "T#",
            diagnosticTypeName(argType));
    }

    if (paramType && i < ParamTypes.size()) {
      Expr *construction = Call->Args[i].get();
      while (construction && construction->ResolvedType && construction->ResolvedType->isReference()) {
        Expr *inner = nullptr;
        if (auto *cast = dynamic_cast<CastExpr *>(construction);
            cast && (cast->Kind == CastKind::Implicit || cast->Kind == CastKind::Ascription))
          inner = cast->Expression.get();
        else if (auto *unsafe = dynamic_cast<UnsafeExpr *>(construction))
          inner = unsafe->Expression.get();
        if (!inner || !inner->ResolvedType || !construction->ResolvedType->equals(*inner->ResolvedType)) break;
        construction = inner;
      }
      AccessPath argPath =
          canonicalizeAccessPath(makeAccessPath(construction));
      if (argPath) {
        PALOperationClass access = PALOperationClass::SharedPayloadBorrow;
        if (isCallerCeded || (isCededParam && !isCedeParamImplicitlyExempt)) {
          access = PALOperationClass::Invalidation;
        } else if (paramIsHatted && paramIsRebindable) {
          access = PALOperationClass::HandleRebind;
        } else if (paramIsValueMutable) {
          access = PALOperationClass::ExclusivePayloadBorrow;
        } else if (paramIsHatted) {
          access = PALOperationClass::HandleViewBorrow;
        }

        PALBorrowReceiptPtr acquired;
        if (auto *reference = dynamic_cast<UnaryExpr *>(construction);
            reference && reference->Op == TokenType::Ampersand &&
            reference->ResolvedType && reference->ResolvedType->isReference()) {
          acquired = reference->AcquiredBorrow;
          const auto operand = makeAccessPath(reference->RHS.get());
          auto *selection = dynamic_cast<UnaryExpr *>(reference->RHS.get());
          const bool descriptor =
              (selection && selection->Op == TokenType::Ampersand && selection->SelectsHandleIdentity) ||
              (reference->RHS->IsAbstractWholeValue && reference->RHS->ResolvedType &&
               reference->RHS->ResolvedType->isReference());
          SymbolInfo *binding = nullptr;
          if (operand.RootID) CurrentScope->findSymbolByID(operand.RootID, binding);
          if (descriptor && !(operand == argPath)) {
            acquired.reset(); // The existing path does not prove this descriptor view.
          } else if (!descriptor && binding && binding->CurrentReferenceTargets) {
            const auto &targets = *binding->CurrentReferenceTargets;
            if (targets.size() != 1) acquired.reset();
            else {
              auto current = targets.front();
              current.Projections.insert(current.Projections.end(), operand.Projections.begin(), operand.Projections.end());
              if (!(current == argPath)) acquired.reset();
            }
          }
        }
        if (auto *member = dynamic_cast<MemberExpr *>(construction);
            member && member->ResolvedType && member->ResolvedType->isReference() &&
            isMemberReferenceConstruction(member)) {
          acquired = member->AcquiredBorrow;
          const auto operand = makeAccessPath(member);
          SymbolInfo *binding = nullptr;
          if (operand.RootID) CurrentScope->findSymbolByID(operand.RootID, binding);
          if (binding && binding->CurrentReferenceTargets) {
            const auto &targets = *binding->CurrentReferenceTargets;
            if (targets.size() != 1) acquired.reset();
            else {
              auto current = targets.front();
              current.Projections.insert(current.Projections.end(),
                  operand.Projections.begin(), operand.Projections.end());
              if (!(current == argPath)) acquired.reset();
            }
          }
        }
        auto conflict = PALCheckerState.verifyArgumentBorrow(argPath, access, acquired);
        if (conflict) {
          error(Call->Args[i].get(), DiagID::ERR_CALL_ARGUMENT_ALIAS_CONFLICT,
                argPath.toLegacyString(), conflict->displayPath());
          recordPALConflict(Call->Args[i].get(), access, argPath, *conflict);
        }

        callArgPALFacts.push_back({argPath, access, Call->Args[i].get()});
      }
    }

    if (IsVariadic && i >= ParamTypes.size())
      continue;
    if (i >= ParamTypes.size())
      break;

    // Morphology Check for Argument
    bool paramIsMorphicExempt = false;
    if (Fn && i < Fn->Args.size()) {
      paramIsMorphicExempt = Fn->Args[i].IsMorphicExempt;
    } else if (Ext && i < Ext->Args.size()) {
      paramIsMorphicExempt = Ext->Args[i].IsMorphicExempt;
    }
    bool morphologyValid = true;
    if (!paramIsMorphicExempt) {
      MorphKind targetMorph = morphKindFromType(paramType);
      MorphKind sourceMorph = getSyntacticMorphology(Call->Args[i].get());
      std::string ctx = "arg " + std::to_string(i + 1);
      morphologyValid = checkStrictMorphology(
          Call->Args[i].get(), targetMorph, sourceMorph, ctx);
      // A handle supplied where a payload value is expected still needs the
      // concrete type-mismatch diagnostic used by the common-mistake guide.
      if (!morphologyValid && targetMorph == MorphKind::None)
        morphologyValid = true;
    } else if (paramType && paramType->isRawPointer() &&
               isUnnarrowedBareNullableRawExpr(Call->Args[i].get())) {
      error(Call->Args[i].get(), DiagID::ERR_MORPHOLOGY_MISMATCH,
            paramType->IsNullable ? "?" : "*", "value");
      morphologyValid = false;
    }

    bool diagnosedNull = false;
    if (paramType && paramType->isRawPointer() &&
        !paramType->IsNullable && argType && argType->isNullType()) {
      error(Call->Args[i].get(), DiagID::ERR_NONZERO_RAW_NULL_FLOW,
            paramType->toString());
      diagnosedNull = true;
    }

    bool consumingFunctionToDyn = false;
    if (isCededParam && paramType && argType &&
        paramType->isDynFn() && argType->isFunction()) {
      Expr *coercionSource = d3UnwrapSourceExpr(Call->Args[i].get());
      auto *coercionVariable = d3WholePlaceVariable(coercionSource);
      SymbolInfo *coercionInfo = nullptr;
      std::string coercionName =
          coercionVariable ? coercionVariable->Name : std::string();
      if (coercionVariable &&
          CurrentScope->findVariableWithDeref(coercionVariable->Name,
                                              coercionInfo, coercionName) &&
          coercionInfo && coercionInfo->HasClosureBoundarySummary) {
        auto targetFn = std::static_pointer_cast<DynFnType>(paramType);
        auto sourceFn = std::static_pointer_cast<FunctionType>(argType);
        consumingFunctionToDyn =
            static_cast<int>(sourceFn->ReceiverMode) <=
                static_cast<int>(targetFn->ReceiverMode) &&
            sourceFn->ParamTypes.size() == targetFn->ParamTypes.size() &&
            isTypeCompatible(targetFn->ReturnType, sourceFn->ReturnType);
        for (size_t index = 0;
             consumingFunctionToDyn && index < targetFn->ParamTypes.size();
             ++index) {
          consumingFunctionToDyn =
              isTypeCompatible(targetFn->ParamTypes[index],
                               sourceFn->ParamTypes[index]);
        }
      }
    }
    const bool rebindableRawOuterNullMismatch =
        paramIsHatted && paramIsRebindable && paramType && argType &&
        paramType->isRawPointer() && argType->isRawPointer() &&
        paramType->IsNullable != argType->IsNullable;
    const bool legacyTypeMismatch =
        morphologyValid && !diagnosedNull && !consumingFunctionToDyn &&
        !(paramType && paramType->typeKind == Type::DynTrait && lacksPayloadCapability) &&
        (!isTypeCompatible(paramType, argType) ||
         !planDynArgument(Call->DynArguments, i, Call->Args[i].get(), argType,
                          paramType, paramIsValueMutable) ||
         rebindableRawOuterNullMismatch);
    if (d3ObservationInput && i == 0)
      d3LegacyTypeMismatch = legacyTypeMismatch;
    if (legacyTypeMismatch) {
      const auto failureStart = DiagnosticEngine::records().size();
      error(Call->Args[i].get(),
            DiagID::ERR_SEMA_TYPE_MISMATCH_FOR_ARGUMENT_EXPECTED_GOT,
            std::to_string(i + 1), diagnosticTypeName(paramType),
            diagnosticTypeName(argType));
      if (SemanticEvidence::dynEnabled() && !m_D3SpeculativeCallDepth &&
          !m_IsPrecomputingCaptures && paramType && paramType->typeKind == Type::DynTrait) {
        DynArgumentPlan rejected;
        rejected.Target = std::static_pointer_cast<DynTraitType>(paramType);
        rejected.Source = argType;
        rejected.Forwarded = argType && argType->typeKind == Type::DynTrait;
        rejected.Writable = paramIsValueMutable;
        rejected.Path = makeAccessPath(Call->Args[i].get());
        SemanticEvidence::recordDyn(*rejected.Target, Call->Args[i]->Loc, failureStart,
                                    nullptr, &rejected);
      }
    } else if (paramType && argType && paramType->isShape() && argType->isRawPointer()) {
      auto shp = std::static_pointer_cast<toka::ShapeType>(paramType);
      if (shp->Name == "str") {
        Call->Args[i]->ResolvedType = paramType;
      }
    }

    // [v0.20 Raw Pointer Hat Unification] Class 3 NonZeroFact invalidation
    {
      Expr *argScan = Call->Args[i].get();
      while (auto *C = dynamic_cast<CastExpr *>(argScan))
        argScan = C->Expression.get();
      bool argRequestsSlotMutation = paramIsRebindable || paramIsValueMutable;
      while (auto *U = dynamic_cast<UnaryExpr *>(argScan)) {
        if (U->IsRebindable || U->IsValueMutable)
          argRequestsSlotMutation = true;
        argScan = U->RHS.get();
      }
      if (auto *M = dynamic_cast<MemberExpr *>(argScan)) {
        if (M->Member.find('#') != std::string::npos)
          argRequestsSlotMutation = true;
      }
      if (argRequestsSlotMutation) {
        std::string argPathStr = getPathString(Call->Args[i].get());
        if (!argPathStr.empty())
          invalidateNonZeroFactForPath(argPathStr);
      }
    }
  }
  invalidateAliasedNonZeroFacts();

  auto finalizeD3Observation = [&]() {
    if (!d3ObservationInput)
      return;
    Expr *actual = Call->Args.empty() ? nullptr : Call->Args.front().get();
    D3ObservationSentinel d3PostBefore =
        captureD3ObservationSentinel(Call, actual);

    auto &input = *d3ObservationInput;
    if (!d3LegacyArgumentType && actual)
      d3LegacyArgumentType = actual->ResolvedType;
    if (!d3LegacyArgumentType) {
      Expr *source = d3UnwrapSourceExpr(actual);
      if (auto *variable = d3WholePlaceVariable(source)) {
        SymbolInfo *info = nullptr;
        std::string actualName = variable->Name;
        if (CurrentScope->findVariableWithDeref(variable->Name, info,
                                                actualName) &&
            info)
          d3LegacyArgumentType = info->TypeObj;
      }
    }

    input.Pre.NestedObservation =
        d3ExpressionContainsEvaluatedCall(actual);
    input.Post.ActualType =
        d3LegacyArgumentType
            ? d3LegacyArgumentType->canonicalIdentity()
            : "";
    input.Post.TypeCategory =
        classifyD3TypeCategory(d3LegacyArgumentType);
    input.Post.CopyProof = lookupD3CopyProof(d3LegacyArgumentType);
    input.Post.OwnershipProof =
        lookupD3OwnershipProof(d3LegacyArgumentType);
    input.Post.BoundaryAccess = D3BoundaryAccess::None;
    if (input.Pre.ActualCategory == D3ActualCategory::WholePlace) {
      if (callArgPALFacts.size() != 1) {
        input.Post.BoundaryAccess = D3BoundaryAccess::Unsupported;
      } else {
        switch (callArgPALFacts.front().Access) {
        case PALOperationClass::SharedPayloadBorrow:
        case PALOperationClass::HandleViewBorrow:
          input.Post.BoundaryAccess = D3BoundaryAccess::SharedBorrow;
          break;
        case PALOperationClass::Invalidation:
          input.Post.BoundaryAccess = D3BoundaryAccess::Invalidation;
          break;
        case PALOperationClass::PayloadWrite:
        case PALOperationClass::ExclusivePayloadBorrow:
        case PALOperationClass::HandleRebind:
        case PALOperationClass::ExclusiveMutation:
          input.Post.BoundaryAccess = D3BoundaryAccess::Unsupported;
          break;
        }
      }
    }
    input.Post.CleanupWitness = input.Pre.SourceWitness + ":cleanup";
    switch (input.Post.OwnershipProof) {
    case D3OwnershipProof::Owned:
      input.Post.SourceLiability =
          input.Pre.ActualCategory == D3ActualCategory::WholeTemporary
              ? D3LiabilityFact::temporary(input.Post.CleanupWitness)
              : D3LiabilityFact::sourcePlace(input.Post.CleanupWitness);
      break;
    case D3OwnershipProof::Trivial:
    case D3OwnershipProof::Borrowed:
      input.Post.SourceLiability = D3LiabilityFact::noLiability();
      break;
    case D3OwnershipProof::Shared:
    case D3OwnershipProof::Indeterminate:
      input.Post.SourceLiability = D3LiabilityFact::noLiability();
      break;
    }
    input.Post.LegacyTypeMismatch = d3LegacyTypeMismatch;
    input.Post.LegacySucceeded = true;
    const auto &diagnostics = DiagnosticEngine::records();
    for (size_t index = d3DiagnosticStart; index < diagnostics.size(); ++index) {
      input.Post.LegacyDiagnosticCodes.push_back(diagnostics[index].Code);
      if (diagnostics[index].Level == DiagLevel::Error)
        input.Post.LegacySucceeded = false;
    }
    input.Post.AdmissionFactsComplete =
        d3LegacyArgumentType && !d3LegacyArgumentType->isUnknown() &&
        input.Post.TypeCategory != D3TypeCategory::Indeterminate;
    input.Post.WholePlaceEligible =
        input.Pre.ActualCategory == D3ActualCategory::WholePlace &&
        input.Pre.SourceStateBefore == "Live" &&
        input.Pre.PALStateBefore == "Free" && !input.Pre.SourcePlaceAlias;
    input.Post.LiabilityComplete =
        input.Post.OwnershipProof != D3OwnershipProof::Indeterminate &&
        input.Post.SourceLiability.valid();
    input.Post.RegionFactsComplete =
        !input.Pre.ReturnDependencyOrRegionEscape &&
        input.Post.BoundaryAccess != D3BoundaryAccess::Unsupported;

    m_D3ObservationSession->noteFactoryInvocation();
    D3FactoryObservationRecord factoryRecord =
        DirectCallObservationFactory::observe(std::move(input));
    D3ObservationSentinel d3PostAfter =
        captureD3ObservationSentinel(Call, actual);
    std::vector<std::string> postDifferences =
        differingD3SentinelFields(d3PostBefore, d3PostAfter);

    D3ObservationEnvelope envelope(std::move(factoryRecord));
    envelope.PreFactCaptureUnchanged = d3PreCaptureUnchanged;
    envelope.PostCacheAndFactoryUnchanged = postDifferences.empty();
    for (const auto &field : d3PreCaptureDifferences)
      envelope.DifferingSentinelFields.push_back("pre." + field);
    for (const auto &field : postDifferences)
      envelope.DifferingSentinelFields.push_back("post." + field);
    m_D3ObservationSession->append(std::move(envelope));
    d3ObservationScope.reset();
  };

  // Trusted atomic wrappers preserve Ordering as a runtime enum value, but a
  // direct enum literal can be rejected here with a stable source diagnostic.
  // Dynamic values are validated by the operation-specific CodeGen switch.
  validateAtomicOrderingArguments(Fn, Call->Args);

  // An ordinary synchronous init call establishes Live at the caller
  // boundary.  An Outcome Contract instead leaves the exact place in a
  // private {Never, Live} quarantine until its direct match selects one
  // declared result variant.
  const bool hasOutcomeContract =
      Fn && Fn->ResolvedOutcomeTransition.has_value();
  const bool hasRecheckedOutcomeContract = hasOutcomeContract && Fn->Body;
  const bool hasAttestedOutcomeContract =
      hasOutcomeContract && !Fn->Body &&
      Fn->HasSemanticManifestAttestationCandidate;
  if (hasOutcomeContract && !Fn->Body && !hasAttestedOutcomeContract) {
    DiagnosticEngine::report(getLoc(Call),
                             DiagID::ERR_OUTCOME_BODY_RECHECK_REQUIRED,
                             Call->Callee);
    HasError = true;
  }
  if (hasRecheckedOutcomeContract || hasAttestedOutcomeContract) {
    Call->RequiresOutcomeMatch = true;
    Call->OutcomeMatchConsumed = false;
    m_OutcomePendingCalls.push_back(Call);
  }
  for (SymbolInfo *place : completedInitPlaces) {
    if (hasRecheckedOutcomeContract || hasAttestedOutcomeContract) {
      const PlaceStateFact pending =
          PlaceStateFact(PlaceState::Never).join(PlaceState::Live);
      if (place->ExactPlace.transitionWhole(PlaceState::Never, pending))
        place->InitMask = 0;
    } else {
      if (place->ExactPlace.transitionWhole(PlaceState::Never,
                                            PlaceState::Live)) {
        place->InitMask = ~0ULL;
        place->ExactPlace.repopulateAllProjections();
      }
    }
  }

  for (size_t i = 0; i < callArgPALFacts.size(); ++i) {
    for (size_t j = i + 1; j < callArgPALFacts.size(); ++j) {
      const auto &lhs = callArgPALFacts[i];
      const auto &rhs = callArgPALFacts[j];
      PALConflict lhsOrigin{lhs.Path, PathState::Free,
                            lhs.Node ? lhs.Node->Loc : SourceLocation{}};
      if (!PALCheckerState.pathsOverlap(lhs.Path, rhs.Path)) {
        recordPALDecision(rhs.Node, SemanticRuleID::PALCall001, rhs.Access,
                          rhs.Path, lhsOrigin, SemanticDecision::Allow,
                          SemanticReason::DisjointPaths);
        continue;
      }
      if (!PALCheckerState.operationsConflict(lhs.Access, rhs.Access)) {
        recordPALDecision(rhs.Node, SemanticRuleID::PALCall001, rhs.Access,
                          rhs.Path, lhsOrigin, SemanticDecision::Allow,
                          SemanticReason::CompatibleSharedAccess);
        continue;
      }

      error(rhs.Node, DiagID::ERR_CALL_ARGUMENT_ALIAS_CONFLICT,
            rhs.Path.toLegacyString(), lhs.Path.toLegacyString());
      recordPALDecision(rhs.Node, SemanticRuleID::PALCall001, rhs.Access,
                        rhs.Path, lhsOrigin, SemanticDecision::Reject,
                        SemanticReason::OverlappingExclusiveAccess, true);
    }
  }

  if (!pendingSignatureCedes.empty()) {
    const auto &records = DiagnosticEngine::records();
    const bool callHasError =
        std::any_of(records.begin() +
                        std::min(signatureCedeDiagnosticStart, records.size()),
                    records.end(), [](const auto &record) {
                      return record.Level == DiagLevel::Error;
                    });
    if (!callHasError) {
      const bool preflightStillValid = std::all_of(
          pendingSignatureCedes.begin(), pendingSignatureCedes.end(),
          [&](const auto &pending) {
            return elaborateSignatureDrivenCedeArgument(
                Call->Args[pending.ArgumentIndex], pending.ArgumentType,
                pending.FormalType, false, true);
          });
      if (!preflightStillValid) {
        error(Call, DiagID::ERR_GENERIC_SEMA,
              "signature-driven cede batch changed during validation");
      } else {
        for (const auto &pending : pendingSignatureCedes) {
          if (!elaborateSignatureDrivenCedeArgument(
                  Call->Args[pending.ArgumentIndex], pending.ArgumentType,
                  pending.FormalType, true, true)) {
            error(Call, DiagID::ERR_GENERIC_SEMA,
                  "signature-driven cede batch commit failed");
            break;
          }
        }
      }
    }
  }
  
  bool isAsync = false;
  if (Fn && Fn->Effect == EffectKind::Async) isAsync = true;
  if (Ext && Ext->Effect == EffectKind::Async) isAsync = true;
  
  // Inject Caller-Side Effect Dependencies
  if (Fn) {
      bool hasExplicitDeps = !Fn->LifeDependencies.empty();

      auto mapParamToArg = [&](const std::string &paramName) -> std::string {
         for (size_t i = 0; i < Fn->Args.size(); ++i) {
            const std::string &argName = Fn->Args[i].Name;
            if (argName == paramName ||
                (paramName.size() > argName.size() &&
                 paramName.compare(0, argName.size(), argName) == 0 &&
                 paramName[argName.size()] == '.')) {
               if (i < Call->Args.size()) {
                   std::string argPath =
                       getDependencyPathString(Call->Args[i].get());
                   if (argPath.empty())
                     return "";
                   if (argName == paramName)
                     return argPath;
                   return argPath + paramName.substr(argName.size());
               }
            }
         }
         return "";
      };

      if (hasExplicitDeps) {
          for (const auto &dep : Fn->LifeDependencies) {
             for (size_t i = 0; i < Fn->Args.size(); ++i) {
                const std::string &argName = Fn->Args[i].Name;
                bool depMatchesArg =
                    argName == dep ||
                    (dep.size() > argName.size() &&
                     dep.compare(0, argName.size(), argName) == 0 &&
                     dep[argName.size()] == '.');
                if (!depMatchesArg)
                   continue;
                if (i >= Call->Args.size())
                   continue;

                std::string structuralArgVar =
                    getPathString(Call->Args[i].get());
                std::string argVar =
                    getDependencyPathString(Call->Args[i].get());
                const bool isCededArg =
                    Fn->Args[i].IsCeded ||
                    dynamic_cast<CedeExpr *>(Call->Args[i].get()) != nullptr;
                if (argVar.empty() && !isCededArg)
                  continue;
                bool isExpressionDependency = structuralArgVar.empty();
                if (!argVar.empty() && argName != dep)
                  argVar += dep.substr(argName.size());

                bool isCurrentFunctionParam = false;
                if (CurrentFunction && !argVar.empty()) {
                  std::string baseArg = argVar;
                  size_t dotPos = baseArg.find('.');
                  if (dotPos != std::string::npos)
                    baseArg = baseArg.substr(0, dotPos);
                  for (const auto &arg : CurrentFunction->Args) {
                    if (arg.Name == baseArg) {
                      isCurrentFunctionParam = true;
                      break;
                    }
                  }
                }

                bool contributedDeps = false;
                SymbolInfo *argInfo = nullptr;
                auto argResolvedType = Call->Args[i]->ResolvedType;
                Expr *unwrappedArg = Call->Args[i].get();
                while (unwrappedArg) {
                  if (auto *c = dynamic_cast<CedeExpr *>(unwrappedArg)) { unwrappedArg = c->Value.get(); continue; }
                  if (auto *cast = dynamic_cast<CastExpr *>(unwrappedArg)) { unwrappedArg = cast->Expression.get(); continue; }
                  if (auto *unsafe = dynamic_cast<UnsafeExpr *>(unwrappedArg)) { unwrappedArg = unsafe->Expression.get(); continue; }
                  break;
                }
                if (auto *var = dynamic_cast<VariableExpr *>(unwrappedArg)) {
                  if (CurrentScope->findSymbol(var->Name, argInfo)) {
                    if (!argResolvedType)
                      argResolvedType = argInfo->TypeObj;
                  }
                }

                bool isUnpackingTask = false;
                if (argResolvedType && argResolvedType->toString().find("TaskHandle") != std::string::npos &&
                    (!ReturnType || ReturnType->toString().find("TaskHandle") == std::string::npos) &&
                    (isTrustedStdTaskBlockOn(Fn) || isSafeSynchronousTaskConsumer(Fn, i))) {
                  isUnpackingTask = true;
                }

                if (isUnpackingTask) {
                  if (argInfo && argInfo->HasTaskResultDependencies) {
                    m_LastLifeDependencies.insert(
                        argInfo->TaskResultDependencySet.begin(),
                        argInfo->TaskResultDependencySet.end());
                    contributedDeps = true;
                  } else if (m_HasTaskResultDependencies) {
                    m_LastLifeDependencies.insert(
                        m_LastTaskResultDependencies.begin(),
                        m_LastTaskResultDependencies.end());
                    contributedDeps = true;
                  } else if (argInfo) {
                    contributedDeps = true;
                  }
                } else {
                  if (argInfo) {
                    if (!argInfo->BorrowedFrom.empty()) {
                      m_LastLifeDependencies.insert(argInfo->BorrowedFrom);
                      if (Fn->Effect == EffectKind::Async || isAsync)
                        m_LastTaskResultDependencies.insert(argInfo->BorrowedFrom);
                      contributedDeps = true;
                    }
                    if (!argInfo->LifeDependencySet.empty()) {
                      m_LastLifeDependencies.insert(
                          argInfo->LifeDependencySet.begin(),
                          argInfo->LifeDependencySet.end());
                      if (Fn->Effect == EffectKind::Async || isAsync)
                        m_LastTaskResultDependencies.insert(
                            argInfo->LifeDependencySet.begin(),
                            argInfo->LifeDependencySet.end());
                      contributedDeps = true;
                    }
                    if (isCededArg && !argInfo->FieldDependencySet.empty()) {
                      for (const auto &pair : argInfo->FieldDependencySet) {
                        m_LastLifeDependencies.insert(
                            pair.second.begin(), pair.second.end());
                        if (Fn->Effect == EffectKind::Async || isAsync)
                          m_LastTaskResultDependencies.insert(
                              pair.second.begin(), pair.second.end());
                        contributedDeps = true;
                      }
                    }
                  }
                  if (isCededArg) {
                    std::set<std::string> cededDeps;
                    bool hasUnknownCededSource = false;
                    collectConsumingExpressionDependencies(
                        Call->Args[i].get(), cededDeps, hasUnknownCededSource,
                        true);
                    if (!cededDeps.empty()) {
                      m_LastLifeDependencies.insert(cededDeps.begin(),
                                                    cededDeps.end());
                      if (Fn->Effect == EffectKind::Async || isAsync)
                        m_LastTaskResultDependencies.insert(cededDeps.begin(),
                                                            cededDeps.end());
                      contributedDeps = true;
                    }
                  }
                }

                bool isDottedDependency = argName != dep;
                bool isLifetimeAnchor = false;
                if (argResolvedType) {
                  auto soul = std::dynamic_pointer_cast<ShapeType>(
                      argResolvedType->getSoulType());
                  isLifetimeAnchor = soul && soul->Decl &&
                                     soul->Decl->HasExplicitDrop &&
                                     ReturnType &&
                                     resolveType(ReturnType)->isReference();
                }
                const bool isCededTaskParam = Fn->Args[i].IsCeded &&
                    ((argResolvedType && isTaskLifetimeCarryingType(argResolvedType)) ||
                     (Fn->Args[i].ResolvedType && isTaskLifetimeCarryingType(Fn->Args[i].ResolvedType)));
                const bool carriesTaskFieldDeps =
                    isCededArg || isCededTaskParam ||
                    ((argResolvedType && isTaskLifetimeCarryingType(argResolvedType)) &&
                     (ReturnType && isTaskLifetimeCarryingType(ReturnType)));
                if (carriesTaskFieldDeps && argInfo && !argInfo->FieldDependencySet.empty()) {
                  for (const auto &pair : argInfo->FieldDependencySet) {
                    m_LastFieldDependencies[pair.first].insert(
                        pair.second.begin(), pair.second.end());
                  }
                }
                if (!isUnpackingTask && !isCededArg && !isCededTaskParam &&
                    !argVar.empty() &&
                    (isExpressionDependency || isDottedDependency ||
                     isCurrentFunctionParam || !contributedDeps ||
                     isLifetimeAnchor)) {
                  m_LastLifeDependencies.insert(argVar);
                  if (Fn->Effect == EffectKind::Async || isAsync)
                    m_LastTaskResultDependencies.insert(argVar);
                }
                if (Fn->Effect == EffectKind::Async || isAsync)
                  m_HasTaskResultDependencies = true;
                recordDecision(
                    Call, isAsync ? SemanticRuleID::AsyncSuspend001
                                  : SemanticRuleID::EffRet001,
                    SemanticOperation::EscapingDependency,
                    SemanticDecision::Allow,
                    SemanticReason::InterfaceContractApplied,
                    argVar.empty() ? dep : argVar, dep,
                    Fn->Args[i].Loc);
                break;
             }
          }
      }
      if (Fn->Effect == EffectKind::Async || isAsync) {
          if (!hasExplicitDeps) {
              m_LastTaskResultDependencies.clear();
              m_HasTaskResultDependencies = true;
          }
          for (size_t i = 0; i < Fn->Args.size(); ++i) {
              Expr *argExpr = i < Call->Args.size() ? Call->Args[i].get() : nullptr;
              if (!argExpr)
                  continue;
              const bool isCededArg =
                  Fn->Args[i].IsCeded ||
                  dynamic_cast<CedeExpr *>(argExpr) != nullptr;
              auto argType = argExpr->ResolvedType;
              SymbolInfo *argInfo = nullptr;
              Expr *base = argExpr;
              while (base) {
                  if (auto *c = dynamic_cast<CedeExpr *>(base)) { base = c->Value.get(); continue; }
                  if (auto *cast = dynamic_cast<CastExpr *>(base)) { base = cast->Expression.get(); continue; }
                  if (auto *unsafe = dynamic_cast<UnsafeExpr *>(base)) { base = unsafe->Expression.get(); continue; }
                  if (auto *mem = dynamic_cast<MemberExpr *>(base)) { base = mem->Object.get(); continue; }
                  break;
              }
              if (auto *var = dynamic_cast<VariableExpr *>(base)) {
                  CurrentScope->findSymbol(var->Name, argInfo);
                  if (!argType && argInfo) argType = argInfo->TypeObj;
              }
              if (argType && (argType->isInteger() || argType->isFloatingPoint() ||
                             argType->isBoolean() || argType->isUnit()))
                  continue;
              if (isCededArg) {
                  if (argInfo) {
                      if (!argInfo->BorrowedFrom.empty())
                          m_LastLifeDependencies.insert(argInfo->BorrowedFrom);
                      if (!argInfo->LifeDependencySet.empty())
                          m_LastLifeDependencies.insert(argInfo->LifeDependencySet.begin(),
                                                        argInfo->LifeDependencySet.end());
                      for (const auto &pair : argInfo->FieldDependencySet) {
                          m_LastLifeDependencies.insert(pair.second.begin(),
                                                        pair.second.end());
                      }
                  }
                  std::set<std::string> cededDeps;
                  bool hasUnknownCededSource = false;
                  collectConsumingExpressionDependencies(
                      argExpr, cededDeps, hasUnknownCededSource, true);
                  m_LastLifeDependencies.insert(cededDeps.begin(),
                                                cededDeps.end());
                  continue;
              }
              std::string argVar = mapParamToArg(Fn->Args[i].Name);
              if (!argVar.empty()) {
                  if (argInfo) {
                      if (!argInfo->BorrowedFrom.empty())
                          m_LastLifeDependencies.insert(argInfo->BorrowedFrom);
                      if (!argInfo->LifeDependencySet.empty())
                          m_LastLifeDependencies.insert(argInfo->LifeDependencySet.begin(),
                                                        argInfo->LifeDependencySet.end());
                  }
                  m_LastLifeDependencies.insert(argVar);
              }
          }
      }

      for (const auto &pair : Fn->MemberDependencies) {
         for (const auto &dep : pair.second) {
             std::string argVar = mapParamToArg(dep);
             if (!argVar.empty()) {
               m_LastFieldDependencies[pair.first].insert(argVar);
               recordDecision(
                   Call, SemanticRuleID::EffMember001,
                   SemanticOperation::MemberDependency,
                   SemanticDecision::Allow,
                   SemanticReason::InterfaceContractApplied,
                   pair.first + "<-" + argVar, dep);
             }
          }
      }

      if (ReturnType && ReturnType->IsCede) {
        recordDecision(Call, SemanticRuleID::OwnCede002,
                       SemanticOperation::OwnershipTransfer,
                       SemanticDecision::Allow,
                       SemanticReason::InterfaceContractApplied, Fn->Name,
                       ReturnType->toString(), Fn->Loc);
      }

      if (SemanticEvidence::isEnabled() && ReturnType &&
          ReturnType->isShape()) {
        std::string returnSoul =
            Type::stripMorphology(ReturnType->getSoulName());
        auto shapeIt = ShapeMap.find(returnSoul);
        if (shapeIt != ShapeMap.end() && shapeIt->second &&
            !shapeIt->second->MangledDestructorName.empty()) {
          recordDecision(Call, SemanticRuleID::OwnResource001,
                         SemanticOperation::InterfaceReplay,
                         SemanticDecision::Allow,
                         SemanticReason::InterfaceContractApplied, Fn->Name,
                         returnSoul, Fn->Loc);
        }
      }
  }

  finalizeD3Observation();

  markExplicitCedeStage0RouteValidationComplete(Call);

  auto completedResultType = ReturnType;
  if (isAsync) {
    completedResultType = resolveType(std::make_shared<ShapeType>(
        "TaskHandle",
        std::vector<std::shared_ptr<toka::Type>>{ReturnType}));
  }
  Call->ResolvedType = completedResultType;
  recordByteBufferExpression(Call, std::none_of(
      DiagnosticEngine::records().begin() + taskResultDiagnosticStart,
      DiagnosticEngine::records().end(), [](const auto &record) { return record.Level == DiagLevel::Error; }));
  recordTaskResultExpression(Call, std::none_of(
      DiagnosticEngine::records().begin() + taskResultDiagnosticStart,
      DiagnosticEngine::records().end(),
      [](const auto &record) { return record.Level == DiagLevel::Error; }));
  if (!isAsync && directHasExternalRoute &&
      std::none_of(DiagnosticEngine::records().begin() +
                       taskResultDiagnosticStart,
                   DiagnosticEngine::records().end(),
                   [](const auto &record) {
                     return record.Level == DiagLevel::Error;
                   })) {
    std::vector<Expr *> actuals;
    actuals.reserve(Call->Args.size());
    for (const auto &argument : Call->Args)
      actuals.push_back(argument.get());
    if (!applyExternalCallEffects(Fn, actuals, checkedDirectSources, Call,
                                  completedResultType)) {
      if (directArgumentRollback)
        directArgumentRollback->reject();
      return Type::fromString("unknown");
    }
  }
  return completedResultType;
}

} // namespace toka
