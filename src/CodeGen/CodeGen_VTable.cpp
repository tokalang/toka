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
#include "toka/CodeGen.h"
#include "toka/DiagnosticEngine.h"
#include "llvm/IR/Comdat.h"
#include "llvm/TargetParser/Triple.h"

namespace toka {

static std::string getTraitFamilyNameForCodeGen(std::string traitName) {
  if (!traitName.empty() && traitName[0] == '@') {
    traitName = traitName.substr(1);
  }

  int balance = 0;
  for (size_t i = 0; i < traitName.size(); ++i) {
    char c = traitName[i];
    if (c == '<' && balance == 0) {
      return traitName.substr(0, i);
    }
    if (c == '<' || c == '(' || c == '[') {
      balance++;
    } else if (c == '>' || c == ')' || c == ']') {
      if (balance > 0)
        balance--;
    }
  }
  return traitName;
}

void toka::CodeGen::genImpl(const toka::ImplDecl *decl, bool declOnly, bool emitLocalBodies) {
  if (!decl->GenericParams.empty()) {
    return;
  }

  // [NEW] Skip Impls for template shapes (they won't have LLVM types)
  if (!resolveType(decl->TypeName, false)) {
    return;
  }

  const std::string ownerTypeName =
      decl->ResolvedOwner
          ? (decl->ResolvedOwner->CodegenName.empty()
                 ? decl->ResolvedOwner->Name
                 : decl->ResolvedOwner->CodegenName)
          : decl->TypeName;
  const std::string ownerLinkName =
      decl->ResolvedOwner &&
              decl->ResolvedOwner->OwnerLinkName.rfind("__toka_owner_", 0) == 0
          ? decl->ResolvedOwner->OwnerLinkName
          : ownerTypeName;
  m_CurrentSelfType = ownerTypeName;
  std::set<std::string> implementedMethods;

  // Methods defined in Impl block
  for (const auto &method : decl->Methods) {
    std::string mangledName;
    if (!method->CodegenName.empty()) {
      mangledName = method->CodegenName;
    } else if (!decl->TraitName.empty()) {
      mangledName = decl->TraitName + "_" + ownerLinkName + "_" + method->Name;
    } else {
      mangledName = ownerLinkName + "_" + method->Name;
    }
    genFunction(method.get(), mangledName,
                declOnly && !(emitLocalBodies && method->InterfaceLocalBody));
    implementedMethods.insert(method->Name);
  }

  // @Encap policies and @Copy markers never participate in a trait vtable.
  if (!decl->TraitName.empty() &&
      getTraitFamilyNameForCodeGen(decl->TraitName) != "Encap" &&
      getTraitFamilyNameForCodeGen(decl->TraitName) != "Copy") {
    const TraitDecl *trait = nullptr;
    std::string traitLookupName = getTraitFamilyNameForCodeGen(decl->TraitName);
    if (m_Traits.count(traitLookupName)) {
      trait = m_Traits[traitLookupName];
    }

    if (trait) {
      for (const auto &method : trait->Methods) {
        if (implementedMethods.count(method->Name))
          continue;

        if (method->Body) {
          // Generate default implementation
          std::string mangledName =
              decl->TraitName + "_" + ownerLinkName + "_" + method->Name;
          genFunction(method.get(), mangledName, declOnly);
        } else {

          error(decl, DiagID::ERR_CODEGEN_MISSING_IMPLEMENTATION_FOR_METHOD_OF_T, method->Name, decl->TraitName);
        }
      }
    } else {
      error(decl, DiagID::ERR_CODEGEN_TRAIT_NOT_FOUND, decl->TraitName);
    }

    // Generate VTable
    if (trait && !declOnly) {
      std::vector<llvm::Constant *> vtableMethods;
      llvm::Type *voidPtrTy =
      llvm::PointerType::getUnqual(m_Context);
      for (const auto &method : trait->Methods) {
        std::string implFuncName;
        for (const auto &implemented : decl->Methods) {
          if (implemented->Name == method->Name &&
              !implemented->CodegenName.empty()) {
            implFuncName = implemented->CodegenName;
            break;
          }
        }
        if (implFuncName.empty())
          implFuncName = decl->TraitName + "_" + ownerLinkName + "_" +
                         method->Name;
        llvm::Function *f = m_Module->getFunction(implFuncName);
        if (f) {
          vtableMethods.push_back(llvm::ConstantExpr::getBitCast(f, voidPtrTy));
        } else {
          vtableMethods.push_back(llvm::Constant::getNullValue(voidPtrTy));
        }
      }

      llvm::ArrayType *arrTy =
          llvm::ArrayType::get(voidPtrTy, vtableMethods.size());
      llvm::Constant *init = llvm::ConstantArray::get(arrTy, vtableMethods);
      std::string vtableName =
          "_VTable_" + ownerLinkName + "_" + decl->TraitName;
      llvm::GlobalVariable *vtableGV =
          m_Module->getGlobalVariable(vtableName);
      if (vtableGV && vtableGV->isDeclaration()) {
        if (vtableGV->getValueType() == arrTy) {
          vtableGV->setInitializer(init);
          vtableGV->setConstant(true);
        } else {
          auto *replacement = new llvm::GlobalVariable(
              *m_Module, arrTy, true, llvm::GlobalValue::ExternalLinkage, init,
              vtableName + ".definition");
          vtableGV->replaceAllUsesWith(replacement);
          vtableGV->eraseFromParent();
          replacement->setName(vtableName);
          vtableGV = replacement;
        }
      } else if (!vtableGV) {
        vtableGV = new llvm::GlobalVariable(
            *m_Module, arrTy, true, llvm::GlobalValue::ExternalLinkage, init,
            vtableName);
      }
      vtableGV->setLinkage(llvm::GlobalValue::LinkOnceODRLinkage);
      llvm::Triple triple(m_Module->getTargetTriple());
      if (triple.supportsCOMDAT()) {
        vtableGV->setComdat(m_Module->getOrInsertComdat(vtableName));
      }
    }
  }

  m_CurrentSelfType = "";
}

std::optional<PhysEntity> CodeGen::genDynMethodCall(
    const MethodCallExpr *expr, llvm::Value *objVal) {
  // --- Dynamic Dispatch (dyn @Trait) ---
  std::string dynamicTypeName = "";
  if (auto *ve = dynamic_cast<const VariableExpr *>(expr->Object.get())) {
    std::string varName = Type::stripMorphology(ve->Name);
    // [Fix] Use Symbol Table typeName instead of legacy m_ValueTypeNames
    if (m_Symbols.count(varName)) {
      std::string vType = m_Symbols[varName].typeName;
      // vType is e.g. *Data or Data
      if (!vType.empty()) {
        if (vType[0] == '*' || vType[0] == '?') {
          dynamicTypeName = vType.substr(1); // Peel pointer
        } else {
          dynamicTypeName = vType; // Already base type (e.g. "Data")
        }
      }
    }
  }

  if (!dynamicTypeName.empty()) {
    std::string traitName = "";
    if (dynamicTypeName.find("dyn @") == 0)
      traitName = dynamicTypeName.substr(5);
    else if (dynamicTypeName.find("dyn@") == 0)
      traitName = dynamicTypeName.substr(4);

    if (!traitName.empty() && m_Traits.count(traitName)) {
      const TraitDecl *trait = m_Traits[traitName];
      int methodIdx = -1;
      const FunctionDecl *methodDecl = nullptr;

      for (size_t i = 0; i < trait->Methods.size(); ++i) {
        if (trait->Methods[i]->Name == expr->Method) {
          methodIdx = i;
          methodDecl = trait->Methods[i].get();
          break;
        }
      }

      if (methodIdx != -1) {
        // 1. Extract Data and VTable
        llvm::Value *dataPtr =
            m_Builder.CreateExtractValue(objVal, 0, "dyn_data");
        llvm::Value *vtablePtr =
            m_Builder.CreateExtractValue(objVal, 1, "dyn_vtable");

        // 2. Load Function Pointer from VTable
        llvm::Type *voidPtrTy =
            llvm::PointerType::getUnqual(m_Context);
        llvm::Type *vtableArrayTy =
            llvm::PointerType::getUnqual(m_Context); // i8**

        llvm::Value *vtableArray =
            m_Builder.CreateBitCast(vtablePtr, vtableArrayTy);
        llvm::Value *funcPtrAddr =
            m_Builder.CreateConstGEP1_32(voidPtrTy, vtableArray, methodIdx);
        llvm::Value *voidFuncPtr = m_Builder.CreateLoad(voidPtrTy, funcPtrAddr);

        // 3. Prepare Arguments
        std::vector<llvm::Value *> args;
        std::vector<llvm::Type *> argTypes;

        // Self (dataPtr)
        args.push_back(dataPtr); // i8* passed to opaque ptr
        argTypes.push_back(llvm::PointerType::getUnqual(m_Context));

        for (size_t index = 0; index < expr->Args.size(); ++index) {
          const auto &arg = expr->Args[index];
          const FunctionDecl::Arg *formal =
              methodDecl && index + 1 < methodDecl->Args.size()
                  ? &methodDecl->Args[index + 1]
                  : nullptr;
          if (formal && formal->IsCeded &&
              !hasValidatedCallTransferElaboration(arg.get()) &&
              isCallTransferSourcePlace(arg.get()) &&
              typeCarriesCleanupLiability(arg->ResolvedType)) {
            error(arg.get(),
                  DiagID::ERR_CODEGEN_MISSING_CALL_TRANSFER_ELABORATION,
                  std::to_string(index + 1), expr->Method);
            return PhysEntity{};
          }
          llvm::Value *av = genExpr(arg.get()).load(m_Builder);
          if (!av)
            return PhysEntity{};
          auto formalType =
              formal
                  ? (formal->ResolvedType
                         ? formal->ResolvedType
                         : lowerTypeSyntax(formal->TypeSyntax, formal->Type))
                  : nullptr;
          llvm::Type *logicalType = formalType ? getLLVMType(formalType) : nullptr;
          const bool aggregateCapture =
              formal && logicalType &&
              (logicalType->isStructTy() || logicalType->isArrayTy()) &&
              !formal->IsRawPointer && !formal->IsReference &&
              !formal->IsUnique && !formal->IsShared;
          if (aggregateCapture) {
            llvm::Value *address = nullptr;
            if (!formal->IsCeded)
              address = genAddr(arg.get());
            if (!address) {
              auto *temporary = createEntryBlockAlloca(
                  av->getType(), nullptr, "dyn.arg.tmp");
              m_Builder.CreateStore(av, temporary);
              address = temporary;
              if (!formal->IsCeded && arg->ResolvedType)
                registerFullExpressionTemporary(temporary, arg->ResolvedType);
            }
            av = address;
          }
          args.push_back(av);
          argTypes.push_back(av->getType());
        }

        bool isSRet = expr->ResolvedType && shouldReturnSRet(expr->ResolvedType);
        llvm::Value *sretAlloc = nullptr;
        if (isSRet) {
            llvm::Type *retLLVMTy = getLLVMType(expr->ResolvedType);
            sretAlloc = createEntryBlockAlloca(retLLVMTy, nullptr, "sret.tmp");
            args.insert(args.begin(), sretAlloc);
            argTypes.insert(argTypes.begin(), llvm::PointerType::getUnqual(m_Context));
        }

        // 4. Determine Return Type
        llvm::Type *retTy = isSRet ? llvm::Type::getVoidTy(m_Context) : resolveType(methodDecl->ReturnType, false);
        llvm::FunctionType *ft =
            llvm::FunctionType::get(retTy, argTypes, false);

        // 5. Call
        llvm::CallInst *ci = m_Builder.CreateCall(ft, voidFuncPtr, args);
        if (isSRet) {
            ci->addParamAttr(0, llvm::Attribute::get(m_Context, llvm::Attribute::StructRet, getLLVMType(expr->ResolvedType)));
            return PhysEntity(sretAlloc, expr->ResolvedType->getSoulName(), getLLVMType(expr->ResolvedType), true);
        }
        if (expr->ResolvedType && expr->ResolvedType->isUnit() &&
            ci->getType()->isVoidTy()) {
          llvm::Type *unitTy = getLLVMType(expr->ResolvedType);
          return PhysEntity(llvm::Constant::getNullValue(unitTy),
                            expr->ResolvedType->toString(), unitTy, false);
        }
        return PhysEntity(ci);
      }
    }
  }
  return std::nullopt;
}

llvm::Value *CodeGen::packDynArgument(const std::string &targetArgType,
                                      const Expr *argExpr, llvm::Value *val) {
  if (targetArgType.size() >= 4 && targetArgType.substr(0, 3) == "dyn") {
    // 1. Identify Trait Name
    std::string traitName = "";
    if (targetArgType.find("dyn @") == 0)
      traitName = targetArgType.substr(5);
    else if (targetArgType.find("dyn@") == 0)
      traitName = targetArgType.substr(4);

    // 2. Identify Concrete Type Name
    std::string concreteName = "";

    // The vtable is emitted against the semantic owner's stable linkage
    // identity, not the source spelling of the concrete type.
    concreteName = ownerLinkName(argExpr->ResolvedType);

    // Legacy Fallback / Refinement
    if (concreteName.empty() || concreteName == "void") {
      if (auto *ve = dynamic_cast<const VariableExpr *>(argExpr)) {
        if (m_Symbols.count(ve->Name)) {
          llvm::Type *ct = m_Symbols[ve->Name].soulType;
          if (m_TypeToName.count(ct))
            concreteName = m_TypeToName[ct];
        }
      } else if (auto *ne = dynamic_cast<const NewExpr *>(argExpr)) {
        concreteName = ne->Type;
      } else if (auto *ie = dynamic_cast<const InitStructExpr *>(argExpr)) {
        concreteName = ie->ShapeName;
      }
    }

    // 3. Construct Fat Pointer
    if (!concreteName.empty() && !traitName.empty()) {
      std::string vtableName = "_VTable_" + concreteName + "_" + traitName;
      llvm::GlobalVariable *vtable =
          m_Module->getGlobalVariable(vtableName);
      if (!vtable) {
        llvm::Type *voidPtrTy = llvm::PointerType::getUnqual(m_Context);
        llvm::ArrayType *arrTy = llvm::ArrayType::get(voidPtrTy, 0);
        vtable = new llvm::GlobalVariable(*m_Module, arrTy, true,
                                         llvm::GlobalValue::ExternalLinkage,
                                         nullptr, vtableName);
      }
      if (vtable) {
        llvm::Type *fatPtrTy = resolveType(targetArgType, false);
        llvm::Value *ctxPtr = m_Builder.CreateBitCast(
            val,
            llvm::PointerType::getUnqual(m_Context));
        llvm::Value *vtablePtr = m_Builder.CreateBitCast(
            vtable,
            llvm::PointerType::getUnqual(m_Context));

        llvm::Value *fatPtr = llvm::UndefValue::get(fatPtrTy);
        fatPtr = m_Builder.CreateInsertValue(fatPtr, ctxPtr, 0);
        fatPtr = m_Builder.CreateInsertValue(fatPtr, vtablePtr, 1);

        // Pass address of Fat Pointer (Struct)
        llvm::AllocaInst *tmp =
            createEntryBlockAlloca(fatPtrTy, nullptr, "dyn_tmp");
        m_Builder.CreateStore(fatPtr, tmp);
        val = tmp;
        // Skip standard casting if we handled it here?
        // paramType is ptr (to dyn struct). val is ptr (to dyn struct).
        // types match.
      }
    }
  }
  return val;
}

} // namespace toka
