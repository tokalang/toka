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
#include "llvm/ADT/StringExtras.h"
#include "llvm/IR/Comdat.h"
#include "llvm/TargetParser/Triple.h"
#include <algorithm>

namespace toka {

void CodeGen::genImpl(const ImplDecl *decl, bool declOnly,
                      bool emitLocalBodies) {
  if (!decl->GenericParams.empty() || !resolveType(decl->TypeName, false))
    return;
  const auto *owner = decl->ResolvedOwner;
  m_CurrentSelfType = !owner                       ? decl->TypeName
                      : owner->CodegenName.empty() ? owner->Name
                                                   : owner->CodegenName;

  // Explicit implementations and specialized defaults both carry the
  // symbol selected by Sema. Synthetic closure invokes also have a symbol,
  // but no ordinary trait declaration or dictionary.
  for (const auto &method : decl->Methods) {
    if (method->CodegenName.empty()) {
      error(method.get(), DiagID::ERR_CODEGEN,
            "missing method linkage identity");
      continue;
    }
    genFunction(method.get(), method->CodegenName,
                declOnly && !(emitLocalBodies && method->InterfaceLocalBody));
  }

  // Static-only defaults outside the synchronous dictionary contract keep
  // their existing lowering. They are never used as dynamic slot targets.
  if (const auto *trait = decl->ResolvedTrait) {
    for (const auto &method : trait->Methods) {
      if (!method->Body ||
          std::any_of(decl->Methods.begin(), decl->Methods.end(),
                      [&](const auto &m) { return m->Name == method->Name; }))
        continue;
      const auto &linkName =
          owner && owner->OwnerLinkName.rfind("__toka_owner_", 0) == 0
              ? owner->OwnerLinkName
              : m_CurrentSelfType;
      genFunction(method.get(),
                  decl->TraitName + "_" + linkName + "_" + method->Name,
                  declOnly);
    }
  }
  m_CurrentSelfType.clear();
}

// A shared scalar method takes self by value. Its dictionary entry must
// accept the borrowed data pointer, just like every other receiver.
static llvm::Function *scalarReceiverEntry(llvm::Function *method,
                                           llvm::FunctionType *slot,
                                           llvm::Type *scalar, bool sret) {
  const unsigned self = sret ? 1 : 0;
  if (!scalar || (!scalar->isIntegerTy() && !scalar->isFloatingPointTy()) ||
      slot->getNumParams() <= self || !slot->getParamType(self)->isPointerTy())
    return nullptr;

  // Allow exactly the receiver substitution. In particular, do not bridge
  // a result, trailing argument or hidden result storage mismatch.
  std::vector<llvm::Type *> types(slot->param_begin(), slot->param_end());
  types[self] = scalar;
  if (llvm::FunctionType::get(slot->getReturnType(), types, slot->isVarArg()) !=
      method->getFunctionType())
    return nullptr;

  auto *module = method->getParent();
  auto name = (method->getName() + ".dyn.scalar").str();
  if (auto *existing = module->getFunction(name))
    return existing;

  auto *entry = llvm::Function::Create(slot, llvm::GlobalValue::InternalLinkage,
                                       name, module);
  auto &context = module->getContext();
  llvm::IRBuilder<> builder(llvm::BasicBlock::Create(context, "entry", entry));
  std::vector<llvm::Value *> args;
  for (auto &arg : entry->args())
    args.push_back(&arg);
  args[self] = builder.CreateLoad(scalar, args[self], "self");
  auto *call = builder.CreateCall(method, args);
  if (sret) {
    auto attr = method->getParamAttribute(0, llvm::Attribute::StructRet);
    entry->addParamAttr(0, attr);
    call->addParamAttr(0, attr);
  }
  if (slot->getReturnType()->isVoidTy())
    builder.CreateRetVoid();
  else
    builder.CreateRet(call);
  return entry;
}

llvm::GlobalVariable *CodeGen::getDynVTable(const DynArgumentPlan &plan,
                                            const Expr *arg) {
  const auto *trait = plan.Target->Trait.Declaration;
  if (!trait || !plan.Implementation || plan.OwnerIdentity.empty() ||
      trait != plan.Implementation->ResolvedTrait ||
      trait->Methods.size() != plan.Slots.size()) {
    error(arg, DiagID::ERR_CODEGEN, "incomplete dyn implementation plan");
    return nullptr;
  }

  // The separator cannot occur inside either hex-encoded identity.
  const std::string name = "_VTable_" +
                           llvm::toHex(plan.Target->schemaIdentity()) + "_" +
                           llvm::toHex(plan.OwnerIdentity);
  std::vector<llvm::Constant *> entries;
  for (const auto &slot : plan.Slots) {
    auto *method = slot.Implementation;
    auto *signature = slot.Signature.get();
    auto *function =
        method ? m_Module->getFunction(method->CodegenName) : nullptr;
    auto &declaration = trait->Methods[entries.size()];
    if (!function || !signature || method->Name != declaration->Name ||
        signature->Name != declaration->Name) {
      error(arg, DiagID::ERR_CODEGEN_MISSING_IMPLEMENTATION_FOR_METHOD_OF_T,
            declaration->Name, trait->Name);
      return nullptr;
    }
    const auto &result = signature->ResolvedReturnType;
    const bool sret = usesStructReturn(signature, result);
    auto *expected =
        lowerFunctionType(signature, signature->Name, result, sret);
    const bool validReturn =
        function->hasStructRetAttr() == sret &&
        (!sret || function->getParamStructRetType(0) == getLLVMType(result));
    if (expected && validReturn && function->getFunctionType() != expected &&
        plan.Source && !signature->Args.empty() && !method->Args.empty() &&
        !signature->Args.front().IsValueMutable &&
        !method->Args.front().IsValueMutable) {
      auto *scalar = getLLVMType(plan.Source->getSoulType());
      function = scalarReceiverEntry(function, expected, scalar, sret);
    }
    if (!expected || !validReturn || !function ||
        function->getFunctionType() != expected) {
      error(arg, DiagID::ERR_CODEGEN,
            "incompatible dyn slot ABI for " + trait->Name +
                "::" + method->Name);
      return nullptr;
    }
    entries.push_back(function);
  }
  auto *type = llvm::ArrayType::get(m_Builder.getPtrTy(), entries.size());
  auto *initializer = llvm::ConstantArray::get(type, entries);
  if (auto *existing = m_Module->getGlobalVariable(name)) {
    if (existing->hasInitializer() && existing->getInitializer() == initializer)
      return existing;
    error(arg, DiagID::ERR_CODEGEN,
          "conflicting dyn implementation for " + trait->Name);
    return nullptr;
  }
  auto *table = new llvm::GlobalVariable(*m_Module, type, true,
                                         llvm::GlobalValue::LinkOnceODRLinkage,
                                         initializer, name);
  if (llvm::Triple(m_Module->getTargetTriple()).supportsCOMDAT())
    table->setComdat(m_Module->getOrInsertComdat(name));
  return table;
}

llvm::Value *CodeGen::packDynArgument(const DynArgumentPlan &plan,
                                      const Expr *arg) {
  // A borrowed view already denotes the caller's pair. Forward its address
  // unchanged. A concrete place instead supplies the first word of a new pair.
  auto *data = emitEntityAddr(arg);
  if (!data || !data->getType()->isPointerTy()) {
    error(arg, DiagID::ERR_CODEGEN, "dyn argument has no data address");
    return nullptr;
  }
  if (plan.Forwarded)
    return data;
  auto *table = getDynVTable(plan, arg);
  if (!table)
    return nullptr;
  auto *ptr = m_Builder.getPtrTy();
  auto *type = llvm::StructType::get(m_Context, {ptr, ptr});
  auto *pair = createEntryBlockAlloca(type, nullptr, "dyn.pair");
  auto *words =
      m_Builder.CreateInsertValue(llvm::UndefValue::get(type), data, 0);
  words = m_Builder.CreateInsertValue(words, table, 1);
  m_Builder.CreateStore(words, pair);
  return pair;
}

PhysEntity CodeGen::genDynMethodCall(const MethodCallExpr *expr,
                                     llvm::Value *pair) {
  const auto &plan = *expr->DynDispatch;
  auto *method = plan.Signature.get();
  const auto *trait = plan.View->Trait.Declaration;
  if (!method || !trait || plan.Slot >= trait->Methods.size() ||
      trait->Methods[plan.Slot].get() != plan.Declaration ||
      method->Args.size() != expr->Args.size() + 1 ||
      !pair->getType()->isStructTy() ||
      pair->getType()->getStructNumElements() != 2) {
    error(expr, DiagID::ERR_CODEGEN, "invalid dyn method plan or receiver");
    return nullptr;
  }

  const auto &result = method->ResolvedReturnType;
  bool sret = usesStructReturn(method, result);
  auto *abi = lowerFunctionType(method, method->Name, result, sret);
  if (!abi)
    return nullptr;
  auto *data = m_Builder.CreateExtractValue(pair, 0, "dyn.data");
  auto *table = m_Builder.CreateExtractValue(pair, 1, "dyn.vtable");
  auto *address =
      m_Builder.CreateConstGEP1_32(m_Builder.getPtrTy(), table, plan.Slot);
  auto *target =
      m_Builder.CreateLoad(m_Builder.getPtrTy(), address, "dyn.slot");

  std::vector<llvm::Value *> args;
  llvm::AllocaInst *storage = nullptr;
  if (sret) {
    storage = createEntryBlockAlloca(getLLVMType(result), nullptr, "dyn.sret");
    args.push_back(storage);
  }
  args.push_back(data);
  if (!lowerMethodArguments(expr, method, abi, false, sret, args))
    return nullptr;
  for (size_t i = 0; i < args.size(); ++i) {
    if (args[i]->getType() != abi->getParamType(i)) {
      error(expr, DiagID::ERR_CODEGEN, "incompatible dyn argument ABI");
      return nullptr;
    }
  }
  auto *call = m_Builder.CreateCall(abi, target, args);
  if (sret) {
    call->addParamAttr(0, llvm::Attribute::get(m_Context,
                                               llvm::Attribute::StructRet,
                                               getLLVMType(result)));
    return PhysEntity(storage, result->getSoulName(), getLLVMType(result),
                      true);
  }
  if (result->isUnit() && call->getType()->isVoidTy()) {
    auto *unit = getLLVMType(result);
    return PhysEntity(llvm::Constant::getNullValue(unit), result->toString(),
                      unit, false);
  }
  return call;
}

} // namespace toka
