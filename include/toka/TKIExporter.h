// Copyright (c) 2026 YiZhonghua<zhyi@dpai.com>. All rights reserved.
#pragma once

#include "toka/AST.h"
#include <llvm/Support/raw_ostream.h>
#include <string>
#include <vector>

namespace toka {

struct InterfaceBodyUses {
  bool Complete = true;
  std::set<const FunctionDecl *> Callees;
  std::set<std::string> UnresolvedCalls;
  std::vector<std::shared_ptr<Type>> ValueTypes;
};

class TKIExporter {
public:
  TKIExporter(llvm::raw_ostream &os) : m_OS(os) {}

  // P2 bodyless attestation signs the declaration-only replay surface. This
  // remains an exporter policy, never a source-level annotation.
  void setRetainOutcomeBodies(bool value) { m_RetainOutcomeBodies = value; }
  void exportModule(const Module &module);
  // Canonical replay surface used by compiler-owned semantic closure
  // construction. It intentionally omits @meta transport fields and @tki
  // audit comments while retaining exactly the declarations replayed by TKI.
  void exportSemanticReplaySurface(const Module &module);
  // Read the final checked AST, not the history of speculative expression checks.
  static InterfaceBodyUses inspectCheckedBody(const FunctionDecl &function);

private:
  llvm::raw_ostream &m_OS;
  int m_Indent = 0;
  bool m_RetainOutcomeBodies = true;
  std::set<const FunctionDecl *> m_LocalBodies;
  InterfaceBodyUses *m_BodyUses = nullptr;
  void selectLocalBodies(const Module &module);

  void indent();
  void write(const std::string &str);
  void writeln(const std::string &str = "");
  void exportDeclarations(const Module &module);

  // Top level declaration exporters
  void exportImport(const ImportDecl &decl);
  void exportTypeAlias(const TypeAliasDecl &decl);
  void exportShape(const ShapeDecl &decl);
  void exportTrait(const TraitDecl &decl);
  void exportImpl(const ImplDecl &decl);
  void exportFunction(const FunctionDecl &decl);
  void exportExtern(const ExternDecl &decl);
  void exportGlobal(const Stmt &stmt);

  // Helper to serialize expressions and statements
  void exportExpr(const Expr *expr, bool stripHats = false);
  void exportStmt(const Stmt *stmt, bool indentStmt = true);
  void exportBlock(const BlockStmt &block);
  void exportPattern(const MatchArm::Pattern *pat);

  // Printing helpers
  void printGenericParams(const std::vector<GenericParam> &params);
  bool printMorphologyWhereConstraints(
      const std::vector<GenericParam> &params);
  void printArg(const FunctionDecl::Arg &arg);
};

} // namespace toka
