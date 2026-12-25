// Copyright (c) 2026 YiZhonghua<zhyi@dpai.com>. All rights reserved.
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
#include "toka/MemberAccess.h"
#include "toka/Sema.h"
#include "toka/SourceManager.h"
#include "toka/Type.h"
#include <algorithm>
#include <memory>
#include <string>
#include <vector>

namespace toka {

static SourceLocation getLoc(ASTNode *Node) { return Node->Loc; }

static bool isReadOnlyReferenceViewExpr(ASTNode *Node, Scope *CurrentScope) {
  if (!Node || !CurrentScope)
    return false;

  if (auto *Cast = dynamic_cast<CastExpr *>(Node))
    return isReadOnlyReferenceViewExpr(Cast->Expression.get(), CurrentScope);
  if (auto *Post = dynamic_cast<PostfixExpr *>(Node))
    return isReadOnlyReferenceViewExpr(Post->LHS.get(), CurrentScope);

  if (auto *VE = dynamic_cast<VariableExpr *>(Node)) {
    std::string actualName = VE->Name;
    SymbolInfo *Info = nullptr;
    if (CurrentScope->findVariableWithDeref(VE->Name, Info, actualName))
      return Info && Info->IsReference() && !Info->IsDeclaredMutable;
  }

  return false;
}

std::shared_ptr<toka::Type> Sema::checkCastExpr(CastExpr *Cast) {
  const size_t castDiagnosticStart = DiagnosticEngine::records().size();
  Cast->AddressSource.reset();
  Cast->RawConstruction.reset();
  Cast->RequiresRawConstruction = false;
  if (!validateResultCedeSyntax(Cast, Cast->TargetTypeSyntax))
    return toka::Type::fromString("unknown");
  validateTypeVisibilityInType(Cast->TargetType, getLoc(Cast));
  auto targetType = resolveType(
      Cast->TargetTypeSyntax
          ? toka::Type::fromSyntax(Cast->TargetTypeSyntax)
          : toka::Type::fromString(Cast->TargetType));
  if (containsInternalPlaceOutcome(targetType))
    error(Cast, DiagID::ERR_PLACE_OUTCOME_INTERNAL_ONLY,
          targetType->toString());
  validateHandleGrammar(getLoc(Cast), targetType);
  const std::vector<std::unique_ptr<Expr>> noCastArguments;
  CallArgumentRollbackGuard rawConstructionRollback(
      *this, noCastArguments,
      Cast->Kind == CastKind::Conversion && Cast->RawWriteRequest &&
          targetType && targetType->isRawPointer(),
      false, false);
  if (m_EnableStage1ExplicitCallerCede && targetType &&
      (targetType->isRawPointer() || targetType->isAddrType() ||
       targetType->isOAddrType())) {
    Expr *source = Cast->Expression.get();
    while (auto *wrapper = dynamic_cast<CastExpr *>(source))
      source = wrapper->Expression.get();
    auto *unary = dynamic_cast<UnaryExpr *>(source);
    auto path = makeAccessPath(source);
    SymbolInfo *binding = nullptr;
    std::string name;
    if (path)
      CurrentScope->findVariableWithDeref(path.RootName, binding, name);
    if (dynamic_cast<AddressOfExpr *>(source) ||
        (unary && unary->Op == TokenType::Ampersand) ||
        (binding && binding->TypeObj && binding->TypeObj->isReference()))
      invalidateReturnSourceProof(source);
  }
  validateDynTraitObjectSafetyInType(targetType, getLoc(Cast));
  if (Cast->Kind == CastKind::Implicit) {
    checkExpr(Cast->Expression.get(), targetType);
    return targetType;
  }

  if (Cast->Kind == CastKind::Ascription && Cast->SourceOperandIsAscribable) {
    if (auto *closure = dynamic_cast<ClosureExpr *>(Cast->Expression.get())) {
      std::vector<std::shared_ptr<Type>> parameterTypes;
      std::shared_ptr<Type> returnType;
      if (targetType->typeKind == Type::Function) {
        auto functionType = std::static_pointer_cast<FunctionType>(targetType);
        parameterTypes = functionType->ParamTypes;
        returnType = functionType->ReturnType;
      } else if (targetType->typeKind == Type::DynFn) {
        auto functionType = std::static_pointer_cast<DynFnType>(targetType);
        parameterTypes = functionType->ParamTypes;
        returnType = functionType->ReturnType;
      }
      if (returnType) {
        closure->InjectedParamTypes = std::move(parameterTypes);
        if (closure->ReturnType.empty() || closure->ReturnType == "unknown")
          closure->ReturnType = returnType->toString();
      }
    }
  }

  auto srcType =
      (Cast->Kind == CastKind::Ascription && Cast->SourceOperandIsAscribable)
          ? checkExpr(Cast->Expression.get(), targetType)
          : checkExpr(Cast->Expression.get());
  bool castExprHadError = false;
  for (size_t i = castDiagnosticStart; i < DiagnosticEngine::records().size();
       ++i) {
    if (DiagnosticEngine::records()[i].Level == DiagLevel::Error) {
      castExprHadError = true;
      break;
    }
  }
  if (Cast->RawWriteRequest && Cast->Kind == CastKind::Conversion &&
      targetType && targetType->isRawPointer() &&
      targetType->getPointeeType()) {
    auto pointee = targetType->getPointeeType();
    auto sourcePointee = srcType ? srcType->getPointeeType() : nullptr;
    if (srcType &&
        (srcType->isAddrType() ||
         (sourcePointee && sourcePointee->IsWritable &&
          !sourcePointee->IsBlocked))) {
      auto writable = std::make_shared<RawPointerType>(pointee->withAttributes(
          true, pointee->IsNullable, pointee->IsBlocked));
      targetType = writable->withAttributes(
          targetType->IsWritable, targetType->IsNullable, targetType->IsBlocked);
    }
    // No other source gets upgraded by the binding request. Leave its target
    // unchanged for the existing cast, provenance and binding-ceiling gates.
  }
  Cast->AddressSource = collectRawAddressSource(Cast->Expression.get());
  if (srcType && srcType->isAddrType() && Cast->Kind == CastKind::Conversion &&
      targetType && targetType->isRawPointer() &&
      targetType->getPointeeType() && targetType->getPointeeType()->IsWritable)
    rawConstructionRollback.arm();

  if (Cast->Kind == CastKind::Ascription) {
    if (castExprHadError || !targetType || targetType->isUnknown() ||
        !srcType || srcType->isUnknown()) {
      return targetType ? targetType : toka::Type::fromString("unknown");
    }
    if (!Cast->SourceOperandIsAscribable) {
      error(Cast, DiagID::ERR_COLON_ASCRIPTION_ON_TYPED_EXPR, Cast->TargetType,
            Cast->TargetType);
      return srcType;
    }
    if (dynamic_cast<UnsetExpr *>(Cast->Expression.get())) {
      m_LastInitMask = 0;
      return targetType;
    }
    if (targetType->isRawPointer() && !targetType->IsNullable &&
        srcType->isNullType()) {
      error(Cast, DiagID::ERR_NONZERO_RAW_NULL_FLOW, targetType->toString());
      return targetType;
    }
    if (isUnnarrowedBareNullableRawExpr(Cast->Expression.get()) &&
        (targetType->isPointer() || targetType->isSmartPointer() ||
         targetType->isReference() || targetType->isAddrType() ||
         targetType->isOAddrType())) {
      error(Cast, DiagID::ERR_MORPHOLOGY_MISMATCH, "?", "value");
      return targetType;
    }
    if (dynamic_cast<const AnonymousRecordExpr *>(Cast->Expression.get())) {
      auto resolvedTarget = resolveType(targetType, false);
      auto resolvedSrc = resolveType(srcType, false);
      auto isAnonShape = [](const std::shared_ptr<toka::Type> &ty) {
        return ty && ty->isShape() &&
               ty->getSoulName().rfind("__Toka_Anon_Rec_", 0) == 0;
      };
      if (resolvedTarget && resolvedTarget->isShape() &&
          !isAnonShape(resolvedTarget) && isAnonShape(resolvedSrc)) {
        error(Cast, DiagID::ERR_TYPE_ASCRIPTION_MISMATCH, Cast->TargetType,
              srcType->toString());
        return targetType;
      }
    }
    if (!isTypeCompatible(targetType, srcType)) {
      error(Cast, DiagID::ERR_TYPE_ASCRIPTION_MISMATCH, Cast->TargetType,
            srcType->toString());
    }
    return targetType;
  }

  if (Cast->Kind == CastKind::Conversion &&
      isUnnarrowedBareNullableRawExpr(Cast->Expression.get())) {
    error(Cast, DiagID::ERR_MORPHOLOGY_MISMATCH, "?", "value");
    return targetType;
  }

  // Rule: Numeric Casts (Always allowed for standard numeric types)
  auto srcTypeResolved = resolveType(srcType, true);
  auto targetTypeResolved = resolveType(targetType, true);
  bool srcIsNumeric =
      srcTypeResolved->isInteger() || srcTypeResolved->isFloatingPoint();
  bool targetIsNumeric =
      targetTypeResolved->isInteger() || targetTypeResolved->isFloatingPoint();

  // Rule: Pointer Morphologies or Addr
  bool srcIsAddr = srcType->isAddrType();
  bool targetIsAddr =
      (Cast->TargetType == "Addr" || resolveType("Addr") == Cast->TargetType);

  bool srcIsRaw = srcType->isRawPointer();
  bool targetIsRaw = targetType->isRawPointer();

  bool srcIsOAddr = srcType->isOAddrType();
  bool targetIsOAddr =
      (Cast->TargetType == "OAddr" || resolveType("OAddr") == Cast->TargetType);

  if (targetIsOAddr) {
    // [User Directive] as OAddr is special and always safe.
    // Skip all borrow registration and checks.
    return targetType;
  }

  if (srcIsOAddr && !targetIsOAddr) {
    DiagnosticEngine::report(getLoc(Cast), DiagID::ERR_CAST_MISMATCH,
                             srcType->toString(), Cast->TargetType);
    HasError = true;
  }

  if (srcIsNumeric && targetIsNumeric) {
    // Normal numeric cast, allow.
  } else if (targetType->isReference()) {
    // [Constitution 1.3] Borrow-Cast: var as &Node or var as &var
    // Re-interpreting identity as a direct borrow view.
    if (srcType && srcType->isRawPointer() && !m_InUnsafeContext &&
        !castExprHadError) {
      error(Cast, DiagID::ERR_RAW_POINTEE_ACCESS_REQUIRES_UNSAFE);
    }
    auto targetInner = targetType->getPointeeType();
    auto srcInner =
        (srcType->isPointer())
            ? std::dynamic_pointer_cast<toka::PointerType>(srcType)
                  ->getPointeeType()
            : srcType;

    bool raisesWritePermission =
        targetInner && targetInner->IsWritable &&
        (isReadOnlyReferenceViewExpr(Cast->Expression.get(), CurrentScope) ||
         !srcInner || !srcInner->IsWritable);
    if (!isTypeCompatible(targetInner, srcInner) || raisesWritePermission) {
      error(Cast, DiagID::ERR_CAST_MISMATCH, srcType->toString(),
            Cast->TargetType);
    }

    if (srcType->isReference()) {
      // [Optimization] Source is already a reference.
      // We are just re-interpreting the type, not creating a new borrow.
      // Skip registration.
      return targetType;
    }

    // Semantic Side-Effect: Register this as a borrow
    Expr *Traverse = Cast->Expression.get();
    // Peel Identity Op if present: ^p -> p
    if (auto *UE = dynamic_cast<UnaryExpr *>(Traverse)) {
      if (UE->Op == TokenType::Caret || UE->Op == TokenType::Tilde ||
          UE->Op == TokenType::Star) {
        Traverse = UE->RHS.get();
      }
    }

    while (true) {
      if (auto *M = dynamic_cast<MemberExpr *>(Traverse)) {
        Traverse = M->Object.get();
      } else if (auto *Idx = dynamic_cast<ArrayIndexExpr *>(Traverse)) {
        Traverse = Idx->Array.get();
      } else {
        break;
      }
    }

    if (auto *Var = dynamic_cast<VariableExpr *>(Traverse)) {
      SymbolInfo *Info = nullptr;
      if (CurrentScope->findSymbol(Var->Name, Info)) {
        // [Fix] Trace to Source for Borrow Registration
        SymbolInfo *EffectiveInfo = Info;
        std::string EffectiveName = Var->Name;
        EffectiveInfo = resolveBorrowSource(EffectiveInfo, EffectiveName);

        if (!m_InLHS) {
          bool isExclusive = targetInner->IsWritable;
          std::string pathToBorrow = EffectiveName;
          if (!pathToBorrow.empty()) {
            if (!PALCheckerState.recordBorrow(
                    canonicalizeAccessPath(makeAccessPath(pathToBorrow)),
                    isExclusive, Cast->Loc)) {
              error(Cast, DiagID::ERR_BORROW_MUT, pathToBorrow);
              if (PALCheckerState.lastConflict()) {
                recordPALConflict(
                    Cast,
                    isExclusive ? PALOperationClass::ExclusivePayloadBorrow
                                : PALOperationClass::SharedPayloadBorrow,
                    canonicalizeAccessPath(makeAccessPath(pathToBorrow)),
                    *PALCheckerState.lastConflict());
              }
            }
            m_LastBorrowSource = pathToBorrow;
          }
        }
      }
    }
  } else if (!m_InUnsafeContext && targetType->isSmartPointer() &&
             !srcType->isSmartPointer() && !srcType->isNullType()) {
    error(Cast, DiagID::ERR_SMART_PTR_FROM_STACK, Cast->TargetType[0]);
  } else if (!m_InUnsafeContext && targetIsRaw &&
             (srcType->isUniquePtr() || srcType->isSharedPtr())) {
    error(Cast, DiagID::ERR_SEMA_IDENTITY_INTRUSION_MANAGED_MEMORY_CANNOT,
          srcType->toString(), Cast->TargetType);
  } else if (targetIsAddr) {
    if (!(srcIsAddr || srcIsRaw || srcIsNumeric || srcType->isUniquePtr() ||
          srcType->isSharedPtr() || srcType->isReference())) {
      error(Cast, DiagID::ERR_CAST_MISMATCH, srcType->toString(),
            Cast->TargetType);
    }
  } else if (srcIsAddr) {
    if (!(targetIsAddr || targetIsRaw || targetIsNumeric)) {
      error(Cast, DiagID::ERR_CAST_MISMATCH, srcType->toString(),
            Cast->TargetType);
    }
  } else if (targetIsOAddr) {
    if (!srcType->isPointer()) {
      error(Cast, DiagID::ERR_CAST_MISMATCH, srcType->toString(),
            Cast->TargetType);
    }
  } else if (targetIsRaw) {
    bool srcIsStr = srcType->isStringType();
    bool srcIsNull = srcType->isNullType();
    auto isKnownZeroAddress = [&](auto &&self, const Expr *expr) -> bool {
      if (auto *number = dynamic_cast<const NumberExpr *>(expr))
        return number->Value == 0;
      if (auto *variable = dynamic_cast<const VariableExpr *>(expr))
        return variable->Name == "ADDR0";
      if (auto *innerCast = dynamic_cast<const CastExpr *>(expr))
        return self(self, innerCast->Expression.get());
      return false;
    };
    if (srcIsNull && !targetType->IsNullable) {
      error(Cast, DiagID::ERR_NONZERO_RAW_NULL_FLOW, targetType->toString());
    }
    if (!targetType->IsNullable &&
        isKnownZeroAddress(isKnownZeroAddress, Cast->Expression.get())) {
      error(Cast, DiagID::ERR_NONZERO_RAW_NULL_FLOW, targetType->toString());
    }
    if (srcIsRaw && srcType->IsNullable && !targetType->IsNullable) {
      error(Cast, DiagID::ERR_NONZERO_RAW_NULL_FLOW, targetType->toString());
    }
    if (srcIsRaw) {
      auto sp = srcType->getPointeeType();
      auto tp = targetType->getPointeeType();
      while (sp && tp && sp->isRawPointer() && tp->isRawPointer()) {
        if (sp->IsNullable != tp->IsNullable) {
          error(Cast, DiagID::ERR_CAST_MISMATCH, srcType->toString(),
                Cast->TargetType);
          break;
        }
        sp = sp->getPointeeType();
        tp = tp->getPointeeType();
      }
    }
    if (!(srcIsAddr || srcIsRaw || srcIsNumeric || srcIsStr || srcIsNull ||
          srcType->isUniquePtr() || srcType->isSharedPtr() ||
          srcType->isReference())) {
      error(Cast, DiagID::ERR_CAST_MISMATCH, srcType->toString(),
            Cast->TargetType);
    }
  } else if (srcIsRaw) {
    if (!(targetIsAddr || targetIsRaw || targetIsNumeric ||
          (m_InUnsafeContext && targetType->isSmartPointer()) ||
          targetType->isReference())) {
      error(Cast, DiagID::ERR_CAST_MISMATCH, srcType->toString(),
            Cast->TargetType);
    }
  } else if (!srcType->equals(*targetType)) {
    // Legacy union reinterpretation and enum casting
    auto srcTypeResolved = resolveType(srcType);
    bool srcIsUnion = false;
    bool srcIsEnum = false;
    std::shared_ptr<ShapeType> st = nullptr;
    if (srcTypeResolved->isShape()) {
      st = std::dynamic_pointer_cast<ShapeType>(srcTypeResolved);
      if (st->Decl && st->Decl->Kind == ShapeKind::Union) {
        srcIsUnion = true;
      } else if (st->Decl && st->Decl->Kind == ShapeKind::Enum) {
        srcIsEnum = true;
      }
    }

    if (srcIsEnum && targetIsNumeric) {
      // Enum can be cast to an integer Discriminant. Valid.
    } else if (srcIsUnion) {
      bool found = false;
      for (const auto &M : st->Decl->Members) {
        auto mType = getPhysicalType(M);
        if (mType && targetType->equals(*mType)) {
          found = true;
          break;
        }
      }
      if (!found) {
        error(Cast, DiagID::ERR_CAST_MISMATCH, srcType->toString(),
              Cast->TargetType);
      }
    } else if (!isTypeCompatible(targetType, srcType)) {
      error(Cast, DiagID::ERR_CAST_MISMATCH, srcType->toString(),
            Cast->TargetType);
    }
  }

  prepareUnsafeRawConstruction(Cast, srcType, targetType, castDiagnosticStart);
  return targetType;
}

} // namespace toka
