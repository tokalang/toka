#include "toka/ModuleResolver.h"
#if !defined(__EMSCRIPTEN__)
#include "toka/MemoryEvidence.h"
#include "toka/SemanticManifestAttestation.h"
#endif
#include "toka/Lexer.h"
#include "toka/Parser.h"
#include "toka/DiagnosticEngine.h"
#include "toka/PathUtils.h"
#include "toka/InterfaceVersion.h"
#include <fstream>
#include <filesystem>
#include <algorithm>
#include <cstring>
#include <iostream>
#include <cstdlib>
#include <sstream>

namespace toka {

static std::string calculateFNV1a(const std::string &str);
static bool isWithinRoot(const std::string &path,
                         const std::vector<std::string> &roots);

ModuleResolver::ModuleResolver(SourceManager &sm,
                               std::vector<std::string> searchPaths,
                               std::map<std::string, std::string> pkgMap,
                               bool preferSource,
                               std::vector<std::string> trustedSystemRoots,
                               std::map<std::string, std::string> packageNodeIds,
                               std::string workspaceNodeId,
                               std::string workspaceRoot,
                               std::string toolchainNodeId,
                               bool validateSemanticManifestAttestations,
                               std::string semanticManifestProvenanceDirectory)
    : m_SourceManager(sm), m_SearchPaths(std::move(searchPaths)),
      m_PkgMap(std::move(pkgMap)),
      m_PackageNodeIds(std::move(packageNodeIds)),
      m_PreferSource(preferSource),
      m_WorkspaceNodeId(std::move(workspaceNodeId)),
      m_WorkspaceRoot(std::move(workspaceRoot)),
      m_ToolchainNodeId(std::move(toolchainNodeId)),
      m_ValidateSemanticManifestAttestations(
          validateSemanticManifestAttestations),
      m_SemanticManifestProvenanceDirectory(
          std::move(semanticManifestProvenanceDirectory)) {
    for (const auto &root : trustedSystemRoots) {
        m_TrustedSystemRoots.push_back(PathUtils::canonicalize(root));
    }
    if (!m_WorkspaceRoot.empty())
        m_WorkspaceRoot = PathUtils::canonicalize(m_WorkspaceRoot);
    const char *useBuildCache = std::getenv("TOKA_USE_LIB_CACHE");
    m_UseBuildCache = useBuildCache && std::string(useBuildCache) == "1";
}

static std::string logicalPathFromRoot(const std::string &canonicalPath,
                                       const std::string &canonicalRoot) {
    std::error_code ec;
    std::filesystem::path relative = std::filesystem::relative(
        std::filesystem::path(canonicalPath), std::filesystem::path(canonicalRoot), ec);
    if (ec || relative.empty() || relative.generic_string().rfind("..", 0) == 0)
        return "";
    std::string logical = PathUtils::normalize(relative.string());
    for (const char *extension : {".tki", ".tk"}) {
        const size_t length = std::strlen(extension);
        if (logical.size() > length &&
            logical.compare(logical.size() - length, length, extension) == 0) {
            logical.resize(logical.size() - length);
            break;
        }
    }
    return logical;
}

struct PackageRootCoordinates {
    std::string LogicalRoot;
    std::string ContainmentRoot;
    std::string EntryStem;
};

static PackageRootCoordinates derivePackageRoots(const std::string &alias,
                                                 const std::string &rawTarget) {
    PackageRootCoordinates coords;
    std::string target = PathUtils::canonicalize(rawTarget);
    while (target.size() > 1 && (target.back() == '/' || target.back() == '\\')) {
        target.pop_back();
    }
    if (target.empty())
        return coords;

    if (target.size() >= 4 &&
        target.compare(target.size() - 4, 4, "/lib") == 0) {
        coords.LogicalRoot = target;
        coords.ContainmentRoot = target;
        return coords;
    }
    std::error_code ec;
    if (!PathUtils::hasTokaSourceExtension(target) &&
        std::filesystem::is_directory(target, ec) &&
        !std::filesystem::is_regular_file(target + ".tk", ec) &&
        !std::filesystem::is_regular_file(target + ".tki", ec)) {
        coords.LogicalRoot = target;
        coords.ContainmentRoot = target;
        return coords;
    }

    std::filesystem::path targetPath(target);
    const std::string parentDir =
        PathUtils::canonicalize(targetPath.parent_path().string());
    if (PathUtils::hasTokaSourceExtension(target)) {
        coords.EntryStem = PathUtils::canonicalize(
            (targetPath.parent_path() / targetPath.stem()).string());
    } else {
        coords.EntryStem = target;
    }

    const std::string normalizedAlias = PathUtils::normalize(alias);
    const size_t libMarker = target.rfind("/lib/");
    if (libMarker != std::string::npos) {
        const std::string candidateRoot = target.substr(0, libMarker + 4);
        const std::string rel = logicalPathFromRoot(target, candidateRoot);
        if (!rel.empty()) {
            const size_t firstSlash = rel.find('/');
            const size_t lastSlash = rel.rfind('/');
            const bool isDirectModule = (firstSlash == std::string::npos);
            const bool isPackageMod =
                (firstSlash != std::string::npos && firstSlash == lastSlash &&
                 rel.size() > 4 &&
                 rel.compare(rel.size() - 4, 4, "/mod") == 0);
            const bool isOfficialModule =
                (firstSlash != std::string::npos && firstSlash == lastSlash &&
                 rel.rfind("official/", 0) == 0);
            const bool matchesAlias =
                (!normalizedAlias.empty() &&
                 (rel == normalizedAlias ||
                  rel == normalizedAlias + "/mod"));
            if (isDirectModule) {
                coords.LogicalRoot = candidateRoot;
                coords.ContainmentRoot = candidateRoot;
                return coords;
            }
            if (isPackageMod ||
                (matchesAlias && rel.size() > 4 &&
                 rel.compare(rel.size() - 4, 4, "/mod") == 0)) {
                coords.LogicalRoot = candidateRoot;
                coords.ContainmentRoot = parentDir;
                return coords;
            }
            if (isOfficialModule || matchesAlias) {
                coords.LogicalRoot = candidateRoot;
                coords.ContainmentRoot = coords.EntryStem;
                return coords;
            }
        }
    }

    coords.LogicalRoot = parentDir;
    coords.ContainmentRoot = parentDir;
    return coords;
}

ShadowModuleCoordinate ModuleResolver::deriveShadowCoordinate(
    const std::string &canonicalPath) const {
    ShadowModuleCoordinate result;
    const std::string normalizedCanonical = PathUtils::canonicalize(canonicalPath);

    // A package node is the authoritative input for package identities.  The
    // installation path is used only to locate the already-locked node; it is
    // never emitted as, or used as, a crate identity.
    bool matchedAnyPackage = false;
    bool hasConflict = false;
    std::string matchedAlias;
    std::string matchedCrateId;
    std::string matchedLogicalPath;
    std::string conflictReason;

    auto aliasBindingIt = m_ResolvedPackageAliases.find(normalizedCanonical);
    for (const auto &entry : m_PkgMap) {
        const bool boundByAlias =
            aliasBindingIt != m_ResolvedPackageAliases.end() &&
            aliasBindingIt->second.count(entry.first) > 0;
        const PackageRootCoordinates roots =
            derivePackageRoots(entry.first, entry.second);
        const bool isEntryFile =
            !roots.EntryStem.empty() &&
            (normalizedCanonical == roots.EntryStem ||
             normalizedCanonical == roots.EntryStem + ".tk" ||
             normalizedCanonical == roots.EntryStem + ".tki");
        const bool withinContainmentRoot =
            isEntryFile ||
            (!roots.ContainmentRoot.empty() &&
             isWithinRoot(normalizedCanonical, {roots.ContainmentRoot}));
        if (!boundByAlias && !withinContainmentRoot)
            continue;

        auto node = m_PackageNodeIds.find(entry.first);
        if (node == m_PackageNodeIds.end() || node->second.empty()) {
            result.Origin = "package";
            result.Reason = "missing locked package node identity for '" + entry.first + "'";
            return result;
        }
        const std::string logical =
            roots.LogicalRoot.empty()
                ? ""
                : logicalPathFromRoot(normalizedCanonical, roots.LogicalRoot);
        if (logical.empty()) {
            result.Origin = "package";
            result.Reason = "cannot derive logical module path below package lib root";
            return result;
        }
        if (!matchedAnyPackage) {
            matchedAnyPackage = true;
            matchedAlias = entry.first;
            matchedCrateId = node->second;
            matchedLogicalPath = logical;
        } else if (node->second != matchedCrateId ||
                   logical != matchedLogicalPath) {
            hasConflict = true;
            if (conflictReason.empty()) {
                conflictReason = "conflicting package root bindings for '" +
                                 matchedAlias + "' and '" + entry.first + "'";
            }
        }
    }
    if (matchedAnyPackage) {
        result.Origin = "package";
        if (hasConflict) {
            result.Reason = conflictReason;
            return result;
        }
        result.Known = true;
        result.CrateId = matchedCrateId;
        result.LogicalModulePath = matchedLogicalPath;
        return result;
    }

    if (isWithinRoot(canonicalPath, m_TrustedSystemRoots)) {
        result.Origin = "toolchain";
        if (m_ToolchainNodeId.empty()) {
            result.Reason = "missing configured toolchain node identity";
            return result;
        }
        for (const auto &root : m_TrustedSystemRoots) {
            if (!isWithinRoot(canonicalPath, {root}))
                continue;
            const std::string logical = logicalPathFromRoot(canonicalPath, root);
            if (logical.empty()) {
                result.Reason = "cannot derive logical module path below toolchain root";
                return result;
            }
            result.Known = true;
            result.CrateId = m_ToolchainNodeId;
            result.LogicalModulePath = logical;
            return result;
        }
    }

    if (!m_WorkspaceRoot.empty() && isWithinRoot(canonicalPath, {m_WorkspaceRoot})) {
        result.Origin = "workspace";
        if (m_WorkspaceNodeId.empty()) {
            result.Reason = "missing workspace node identity";
            return result;
        }
        const std::string logical = logicalPathFromRoot(canonicalPath, m_WorkspaceRoot);
        if (logical.empty()) {
            result.Reason = "cannot derive logical module path below workspace root";
            return result;
        }
        result.Known = true;
        result.CrateId = m_WorkspaceNodeId;
        result.LogicalModulePath = logical;
        return result;
    }

    result.Origin = "unknown";
    result.Reason = "no resolver graph node identity for module";
    return result;
}

static bool isWithinRoot(const std::string &path,
                         const std::vector<std::string> &roots) {
    std::string canonical = PathUtils::canonicalize(path);
    for (std::string root : roots) {
        while (root.size() > 1 && (root.back() == '/' || root.back() == '\\')) {
            root.pop_back();
        }
        if (canonical == root ||
            (canonical.size() > root.size() &&
             canonical.compare(0, root.size(), root) == 0 &&
             (canonical[root.size()] == '/' || canonical[root.size()] == '\\'))) {
            return true;
        }
    }
    return false;
}

bool ModuleResolver::resolveAndParse(const std::string &rawFilename,
                                     std::vector<std::unique_ptr<Module>> &astModules,
                                     const std::string &overrideSourceCode,
                                     bool accumulate) {
    if (!accumulate) {
        m_Visited.clear();
        m_Visited.insert(m_SkippedModules.begin(), m_SkippedModules.end());
        m_ResolutionRecords.clear();
        m_Dependencies.clear();
        m_Roots.clear();
        m_ResolvedPackageAliases.clear();
    }
    m_RecursionStack.clear();
    std::string actualPath;
    if (overrideSourceCode.empty()) {
        actualPath = resolveSourcePath(rawFilename, m_SearchPaths);
    } else {
        actualPath = PathUtils::normalize(rawFilename);
    }
    std::string initialCanonical;
    if (!actualPath.empty()) {
        initialCanonical = PathUtils::canonicalize(actualPath);
        if (std::find(m_Roots.begin(), m_Roots.end(), initialCanonical) == m_Roots.end()) {
            m_Roots.push_back(initialCanonical);
        }
    }
    bool ok = parseRecursive(rawFilename, astModules, overrideSourceCode, &actualPath);
    if (!actualPath.empty()) {
        std::string finalCanonical = PathUtils::canonicalize(actualPath);
        if (finalCanonical != initialCanonical) {
            auto it = std::find(m_Roots.begin(), m_Roots.end(), initialCanonical);
            if (it != m_Roots.end()) {
                *it = finalCanonical;
            }
        }
    }
    return ok;
}

std::string ModuleResolver::resolveSourcePath(const std::string &rawFilename,
                                             const std::vector<std::string> &activeSearchPaths) {
  std::string filename = PathUtils::normalize(rawFilename);

  auto fileExists = [&](const std::string &p) {
    if (m_SourceOverrides.count(PathUtils::canonicalize(p)))
      return true;
    std::error_code ec;
    return std::filesystem::is_regular_file(p, ec);
  };

  auto getBasename = [](const std::string &path) -> std::string {
    size_t lastSlash = path.find_last_of("/\\");
    if (lastSlash == std::string::npos) return path;
    return path.substr(lastSlash + 1);
  };

  bool isStdOrCore = (filename.rfind("std/", 0) == 0) || (filename.rfind("std\\", 0) == 0) ||
                     (filename.rfind("core/", 0) == 0) || (filename.rfind("core\\", 0) == 0);

  bool isCompilingBuildSystem = false;
  if (!m_RecursionStack.empty()) {
    std::string rootBasename = getBasename(m_RecursionStack[0]);
    if (rootBasename == "build.tk" || rootBasename == "Project.tk") {
      isCompilingBuildSystem = true;
    }
  } else {
    std::string rootBasename = getBasename(filename);
    if (rootBasename == "build.tk" || rootBasename == "Project.tk") {
      isCompilingBuildSystem = true;
    }
  }

  bool hasExt = PathUtils::hasTokaSourceExtension(filename);

  std::string resolvedPath = filename;
  bool found = false;

  // 0. Check package aliases.  A package entry may name a root module
  // (for example, `official/compress` -> `.../compress.tk`); imports below
  // that root are resolved next to that module.
  auto resolvePackageTarget = [&](const std::string &mapped) {
    std::string stem = mapped;
    bool mappedIsTk = (mapped.size() >= 3 &&
                       mapped.compare(mapped.size() - 3, 3, ".tk") == 0);
    bool mappedHasExt = PathUtils::hasTokaSourceExtension(mapped);
    if (mappedIsTk) {
      stem = mapped.substr(0, mapped.size() - 3);
      mappedHasExt = false;
    }
    if (!mappedHasExt) {
      std::string mappedTk = stem + ".tk";
      std::string mappedTki = stem + ".tki";
      bool canUseTk = fileExists(mappedTk);
      bool canUseTki = fileExists(mappedTki);

      if (m_PreferSource) {
        if (canUseTk) {
          resolvedPath = mappedTk;
          found = true;
        } else if (canUseTki) {
          resolvedPath = mappedTki;
          found = true;
        } else if (fileExists(mapped)) {
          resolvedPath = mapped;
          found = true;
        }
      } else {
        if (canUseTki) {
          resolvedPath = mappedTki;
          found = true;
        } else if (canUseTk) {
          resolvedPath = mappedTk;
          found = true;
        } else if (fileExists(mapped)) {
          resolvedPath = mapped;
          found = true;
        }
      }
    } else {
      if (fileExists(mapped)) {
        resolvedPath = mapped;
        found = true;
      }
    }
  };

  std::string matchedPackageAlias;
  auto pkgIt = m_PkgMap.find(filename);
  if (pkgIt != m_PkgMap.end()) {
    resolvePackageTarget(pkgIt->second);
    if (found)
      matchedPackageAlias = pkgIt->first;
  } else {
    const std::pair<const std::string, std::string> *bestPrefix = nullptr;
    for (const auto &entry : m_PkgMap) {
      const std::string &alias = entry.first;
      if (filename.size() <= alias.size() ||
          filename.compare(0, alias.size(), alias) != 0 ||
          (filename[alias.size()] != '/' && filename[alias.size()] != '\\')) {
        continue;
      }
      if (!bestPrefix || alias.size() > bestPrefix->first.size()) {
        bestPrefix = &entry;
      }
    }
    if (bestPrefix) {
      std::string mapped = bestPrefix->second;
      if (PathUtils::hasTokaSourceExtension(mapped)) {
        std::filesystem::path path(mapped);
        mapped = (path.parent_path() / path.stem()).string();
      }
      mapped += filename.substr(bestPrefix->first.size());
      resolvePackageTarget(mapped);
      if (found)
        matchedPackageAlias = bestPrefix->first;
    }
  }
  if (found && !matchedPackageAlias.empty()) {
    const std::string canonicalResolved = PathUtils::canonicalize(resolvedPath);
    m_ResolvedPackageAliases[canonicalResolved].insert(matchedPackageAlias);
    if (canonicalResolved.size() >= 4 &&
        canonicalResolved.compare(canonicalResolved.size() - 4, 4, ".tki") == 0) {
      std::string tkPeer = canonicalResolved.substr(0, canonicalResolved.size() - 4) + ".tk";
      m_ResolvedPackageAliases[tkPeer].insert(matchedPackageAlias);
    } else if (canonicalResolved.size() >= 3 &&
               canonicalResolved.compare(canonicalResolved.size() - 3, 3, ".tk") == 0) {
      std::string tkiPeer = canonicalResolved.substr(0, canonicalResolved.size() - 3) + ".tki";
      m_ResolvedPackageAliases[tkiPeer].insert(matchedPackageAlias);
    }
  }
  // 1. Try exact filename
  if (!found && fileExists(filename)) {
    bool shouldPoison = false;
    if (isCompilingBuildSystem && m_RecursionStack.size() >= 1) {
      std::string resBasename = getBasename(filename);
      if (resBasename == "build.tk" || resBasename == "Project.tk" ||
          resBasename == "build.tki" || resBasename == "Project.tki") {
        std::string tkFromFile = filename;
        if (tkFromFile.length() >= 4 && tkFromFile.substr(tkFromFile.length() - 4) == ".tki") {
          tkFromFile.replace(tkFromFile.length() - 4, 4, ".tk");
        }
        if (PathUtils::canonicalize(tkFromFile) == m_RecursionStack[0]) {
          shouldPoison = true;
        }
      }
    }
    if (!isStdOrCore && !shouldPoison) {
      found = true;
    }
  }
  // 2. Try adding .tk or .tki if no extension
  else if (!found && !hasExt && !isStdOrCore) {
    std::string resolvedTki = filename + ".tki";
    std::string resolvedTk = filename + ".tk";

    bool canUseTki = fileExists(resolvedTki);
    bool canUseTk = fileExists(resolvedTk);

    if (isCompilingBuildSystem && m_RecursionStack.size() >= 1) {
      if (getBasename(resolvedTki) == "build.tki" || getBasename(resolvedTki) == "Project.tki") {
        std::string tkFromTki = resolvedTki;
        tkFromTki.replace(tkFromTki.length() - 4, 4, ".tk");
        if (PathUtils::canonicalize(tkFromTki) == m_RecursionStack[0]) {
          canUseTki = false;
        }
      }
      if (getBasename(resolvedTk) == "build.tk" || getBasename(resolvedTk) == "Project.tk") {
        if (PathUtils::canonicalize(resolvedTk) == m_RecursionStack[0]) {
          canUseTk = false;
        }
      }
    }

    if (m_PreferSource) {
      if (canUseTk) {
        resolvedPath = resolvedTk;
        found = true;
      } else if (canUseTki) {
        resolvedPath = resolvedTki;
        found = true;
      }
    } else {
      if (canUseTki) {
        resolvedPath = resolvedTki;
        found = true;
      } else if (canUseTk) {
        resolvedPath = resolvedTk;
        found = true;
      }
    }
  }

  // 3. Try search paths and lib/ paths
  if (!found) {
    std::vector<std::string> pathsToTry;
    pathsToTry.push_back("lib/");
    pathsToTry.push_back("../lib/");
    for (const auto &p : activeSearchPaths) {
      if (!p.empty() && p.back() != '/' && p.back() != '\\') {
        pathsToTry.push_back(p + "/");
      } else {
        pathsToTry.push_back(p);
      }
    }
    for (const auto &p : pathsToTry) {
      std::string libPath = p + filename;
      if (fileExists(libPath)) {
        resolvedPath = libPath;
        found = true;
        break;
      }
      if (!hasExt) {
        if (m_PreferSource) {
          if (fileExists(libPath + ".tk")) {
            resolvedPath = libPath + ".tk";
            found = true;
            break;
          }
          if (fileExists(libPath + ".tki")) {
            resolvedPath = libPath + ".tki";
            found = true;
            break;
          }
        } else {
          if (fileExists(libPath + ".tki")) {
            resolvedPath = libPath + ".tki";
            found = true;
            break;
          }
          if (fileExists(libPath + ".tk")) {
            resolvedPath = libPath + ".tk";
            found = true;
            break;
          }
        }
      }
    }
  }

  if (found) {
    std::string norm = PathUtils::normalize(resolvedPath);
    return norm;
  }
  return "";
}

bool ModuleResolver::parseRecursive(const std::string &filename,
                                    std::vector<std::unique_ptr<Module>> &astModules,
                                    const std::string &overrideSourceCode,
                                    std::string *outActualPath) {
  std::string resolvedPath = filename;
  const std::string *sourceOverride = nullptr;
  std::string originalTkPath = "";
  std::string selectedCachedObjectPath;
  bool selectedCachedInterfaceHasBacking = false;
  if (overrideSourceCode.empty()) {
      resolvedPath = resolveSourcePath(filename, m_SearchPaths);
      if (resolvedPath.empty()) {
          DiagnosticEngine::report(DiagLoc{}, DiagID::ERR_FILE_IO,
                                   "Could not open file: " + PathUtils::normalize(filename));
          return false;
      }
      originalTkPath = PathUtils::canonicalize(resolvedPath);
      std::string canonical = originalTkPath;
      auto overrideIt = m_SourceOverrides.find(canonical);
      if (overrideIt != m_SourceOverrides.end()) {
          sourceOverride = &overrideIt->second;
      }
      const char *envBuildDir = std::getenv("TOKA_BUILD_DIR");
      std::string buildDir = envBuildDir ? envBuildDir : ".toka/build";
      std::string expectedObj = buildDir + "/objects/" + calculateFNV1a(canonical) + ".o";
      std::string expectedTki = buildDir + "/interfaces/" + calculateFNV1a(canonical) + ".tki";
      bool isObjProvided = (m_ProvidedObjects.find(PathUtils::canonicalize(expectedObj)) != m_ProvidedObjects.end());
      bool cacheObjExists = (std::ifstream(expectedObj).good());
      bool cacheTkiExists = (std::ifstream(expectedTki).good());
      bool isRoot = (std::find(m_Roots.begin(), m_Roots.end(), canonical) != m_Roots.end());
      bool shouldUseCachedInterface =
          isObjProvided || ((!m_PreferSource || m_UseBuildCache) && cacheTkiExists);
      if (!sourceOverride && !isRoot && shouldUseCachedInterface) {
          if (cacheTkiExists) {
              resolvedPath = expectedTki;
              selectedCachedInterfaceHasBacking = isObjProvided || cacheObjExists;
              if (selectedCachedInterfaceHasBacking)
                  selectedCachedObjectPath = PathUtils::canonicalize(expectedObj);
          }
      }
  } else {
      resolvedPath = PathUtils::normalize(filename);
      originalTkPath = resolvedPath;
      sourceOverride = &overrideSourceCode;
  }

  // Validate TKI metadata and potentially fallback to .tk
  bool isTki = (resolvedPath.length() >= 4 && resolvedPath.substr(resolvedPath.length() - 4) == ".tki");
  bool fallbackTriggered = false;
  TKICacheStatus cacheStatus = TKICacheStatus::Ok;
  std::string cacheStatusReason = "";
  std::string sourceHash = "";
  TKIMetadata meta;

  if (isTki) {
      if (readTKIMetadata(resolvedPath, meta)) {
          sourceHash = meta.SourceHash;
      }
      // A source-less package still resolves its adjacent interface first.
      // Under the explicit compiler-cache policy, redirect that candidate to
      // the resolver-owned cache tuple derived from its declared source
      // identity before treating any backing object as trusted. This never
      // grants cache provenance to the adjacent TKI itself: the selected
      // `.tki/.o` must both be at their compiler-owned cache locations.
      if (!selectedCachedInterfaceHasBacking && m_UseBuildCache &&
          !meta.SourcePath.empty()) {
          const char *envBuildDir = std::getenv("TOKA_BUILD_DIR");
          if (envBuildDir && envBuildDir[0] != '\0') {
              const std::string sourceIdentity =
                  PathUtils::canonicalize(meta.SourcePath);
              const std::string buildDir = envBuildDir;
              const std::string cacheStem = calculateFNV1a(sourceIdentity);
              const std::string cacheTki =
                  PathUtils::canonicalize(buildDir + "/interfaces/" +
                                           cacheStem + ".tki");
              const std::string cacheObject =
                  PathUtils::canonicalize(buildDir + "/objects/" +
                                           cacheStem + ".o");
              if (std::ifstream(cacheTki).good() &&
                  std::ifstream(cacheObject).good()) {
                  resolvedPath = cacheTki;
                  originalTkPath = sourceIdentity;
                  selectedCachedInterfaceHasBacking = true;
                  selectedCachedObjectPath = cacheObject;
                  meta = {};
                  if (readTKIMetadata(resolvedPath, meta))
                      sourceHash = meta.SourceHash;
              }
          }
      }
      std::string reason;
      const std::string identityPath = originalTkPath.empty()
          ? resolvedPath
          : originalTkPath;
      TKICacheStatus status = validateTKIMetadata(resolvedPath, identityPath,
                                                  reason);
      cacheStatus = status;
      cacheStatusReason = reason;
      if (status != TKICacheStatus::Ok) {
          std::string tkPath = meta.SourcePath;
          if (tkPath.empty()) {
              if (originalTkPath.length() >= 4 && originalTkPath.substr(originalTkPath.length() - 4) != ".tki") {
                  tkPath = originalTkPath;
              }
          }
          if (tkPath.empty()) {
              tkPath = resolvedPath;
              tkPath.replace(tkPath.length() - 4, 4, ".tk");
          }
          if (std::ifstream(tkPath).good()) {
              resolvedPath = tkPath;
              fallbackTriggered = true;
              selectedCachedInterfaceHasBacking = false;
          } else {
              DiagnosticEngine::report(DiagLoc{}, DiagID::ERR_FILE_IO,
                                       "Incompatible or stale interface file: " + PathUtils::normalize(resolvedPath) + " (" + reason + ")");
              return false;
          }
      }
  }

  std::error_code inputError;
  if (!sourceOverride && !std::filesystem::is_regular_file(resolvedPath, inputError)) {
      DiagnosticEngine::report(DiagLoc{}, DiagID::ERR_FILE_IO,
                               "Module input is not a regular file: " + PathUtils::normalize(resolvedPath));
      return false;
  }
  std::string canonicalPath = PathUtils::canonicalize(resolvedPath);
  if (outActualPath) {
      *outActualPath = canonicalPath;
  }

  auto getFileHash = [&](const std::string &filePath) -> std::string {
      std::error_code error;
      if (!std::filesystem::is_regular_file(filePath, error)) return "";
      std::ifstream ifs(filePath, std::ios::binary);
      if (!ifs) return "";
      try {
          std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
          return calculateFNV1a(content);
      } catch (const std::ios_base::failure &) {
          return "";
      }
  };

  bool finalIsInterface = (resolvedPath.length() >= 4 && resolvedPath.substr(resolvedPath.length() - 4) == ".tki");
  std::string contentHash = sourceOverride
      ? calculateFNV1a(*sourceOverride)
      : getFileHash(resolvedPath);
  if (!sourceOverride && contentHash.empty()) {
      DiagnosticEngine::report(DiagLoc{}, DiagID::ERR_FILE_IO,
                               "Could not read module input: " + PathUtils::normalize(resolvedPath));
      return false;
  }
  if (!finalIsInterface) {
      sourceHash = contentHash;
  }

  ModuleResolutionInfo info;
  info.CanonicalPath = canonicalPath;
  info.IsInterface = finalIsInterface;
  info.FallbackTriggered = fallbackTriggered;
  info.CacheStatus = cacheStatus;
  info.CacheStatusReason = cacheStatusReason;
  info.SourceHash = sourceHash;
  info.ContentHash = contentHash;
  if (finalIsInterface) info.ReplaySurfaceHash = meta.ReplaySurfaceHash;
  // Prefer the resolver-selected source candidate over interface metadata.
  // `source_path` remains untrusted loading/cache metadata in Slice 0 and can
  // never grant a shadow crate coordinate by itself.
  const std::string shadowIdentityPath = originalTkPath.empty()
      ? canonicalPath
      : originalTkPath;
  info.ShadowCoordinate = deriveShadowCoordinate(shadowIdentityPath);
  info.MemoryEvidenceStatus = "NotApplicable";
  info.SemanticManifestAttestationStatus = "NotApplicable";
  if (finalIsInterface) {
      info.SourcePath = meta.SourcePath;
  } else {
      info.SourcePath = canonicalPath;
  }
  m_ResolutionRecords[canonicalPath] = info;

  // Check recursion stack for circular dependency
  for (const auto &f : m_RecursionStack) {
    if (f == canonicalPath) {
      std::string dir1 = PathUtils::normalize(std::filesystem::absolute(canonicalPath).parent_path().string());
      std::string dir2 = PathUtils::normalize(std::filesystem::absolute(f).parent_path().string());
      if (dir1 == dir2) {
        // Allow circular imports within the same physical directory to allow modular file splitting
        return true;
      }
      std::string chain;
      for (const auto &s : m_RecursionStack)
        chain += s + " -> ";
      chain += canonicalPath;
      DiagnosticEngine::report(DiagLoc{}, DiagID::ERR_FILE_IO,
                               "Circular dependency detected: " + chain);
      return false;
    }
  }

  if (m_Visited.count(canonicalPath))
    return true;
  m_Visited.insert(canonicalPath);
  m_RecursionStack.push_back(canonicalPath);

  struct StackGuard {
      std::vector<std::string> &stack;
      StackGuard(std::vector<std::string> &s) : stack(s) {}
      ~StackGuard() { stack.pop_back(); }
  } guard(m_RecursionStack);

  std::string parserPath = (finalIsInterface && !meta.SourcePath.empty())
      ? PathUtils::canonicalize(meta.SourcePath)
      : resolvedPath;

  SourceLocation startLoc;
  if (sourceOverride) {
      startLoc = m_VersionedSources
          ? m_SourceManager.addFileVersion(resolvedPath, *sourceOverride)
          : m_SourceManager.addFile(resolvedPath, *sourceOverride);
  } else if (finalIsInterface && !meta.SourcePath.empty()) {
      std::ifstream input(resolvedPath);
      if (!input) {
          DiagnosticEngine::report(DiagLoc{}, DiagID::ERR_FILE_IO,
                                   "Failed to load interface file: " + resolvedPath);
          return false;
      }
      std::stringstream buffer;
      buffer << input.rdbuf();
      startLoc = m_SourceManager.addFile(parserPath + "#interface", buffer.str());
  } else {
      startLoc = m_VersionedSources
          ? m_SourceManager.loadFileVersion(resolvedPath)
          : m_SourceManager.loadFile(resolvedPath);
  }

  if (startLoc.isInvalid()) {
    if (overrideSourceCode.empty()) {
      DiagnosticEngine::report(DiagLoc{}, DiagID::ERR_FILE_IO,
                               "Failed to load file via SourceManager: " + resolvedPath);
    }
    return false;
  }
  std::string code(m_SourceManager.getBufferData(startLoc));

  Lexer lexer(code.c_str(), startLoc);
  auto tokens = lexer.tokenize();

  Parser parser(tokens, parserPath);
  auto module = parser.parseModule();
  if (!module) {
    return false;
  }

  module->SourcePath = (finalIsInterface && !meta.SourcePath.empty())
      ? PathUtils::canonicalize(meta.SourcePath)
      : canonicalPath;
  module->ResolvedPath = canonicalPath;
  module->IsRootModule = (m_RecursionStack.size() == 1);
  module->IsInterface = finalIsInterface;
  module->HasLocalBodyPolicy = finalIsInterface &&
      meta.LocalBodyPolicy == TOKA_LOCAL_BODY_POLICY;
  std::set<std::string> seen;
  if (module->HasLocalBodyPolicy) {
    std::map<std::string, FunctionDecl *> definitions;
    std::set<FunctionDecl *> templates;
    for (size_t i = 0; i < module->Functions.size(); ++i)
      definitions["f/" + std::to_string(i)] = module->Functions[i].get();
    for (size_t i = 0; i < module->Traits.size(); ++i)
      for (size_t j = 0; j < module->Traits[i]->Methods.size(); ++j) {
        auto *method = module->Traits[i]->Methods[j].get();
        definitions["t/" + std::to_string(i) + "/" + std::to_string(j)] = method;
        templates.insert(method);
      }
    for (size_t i = 0; i < module->Impls.size(); ++i)
      for (size_t j = 0; j < module->Impls[i]->Methods.size(); ++j) {
        definitions["i/" + std::to_string(i) + "/" + std::to_string(j)] =
            module->Impls[i]->Methods[j].get();
        if (!module->Impls[i]->GenericParams.empty())
          templates.insert(module->Impls[i]->Methods[j].get());
      }
    std::istringstream entries(meta.LocalBodyDefinitions);
    std::string id;
    while (std::getline(entries, id, ',')) {
      auto found = definitions.find(id);
      if (!seen.insert(id).second || found == definitions.end() ||
          !found->second->Body) {
        DiagnosticEngine::report(DiagLoc{}, DiagID::ERR_FILE_IO,
                                 "Invalid executable interface definition: " + id);
        return false;
      }
      if (!found->second->GenericParams.empty() || templates.count(found->second))
        found->second->InterfaceTemplateBody = true;
      else found->second->InterfaceLocalBody = true;
    }
    if (seen.empty()) {
      DiagnosticEngine::report(DiagLoc{}, DiagID::ERR_FILE_IO,
                               "Missing executable interface definitions");
      return false;
    }
  }
  if (finalIsInterface) {
    for (size_t i = 0; i < module->Traits.size(); ++i)
      for (size_t j = 0; j < module->Traits[i]->Methods.size(); ++j) {
        auto *method = module->Traits[i]->Methods[j].get();
        if (method->Body && !seen.count("t/" + std::to_string(i) + "/" +
                                       std::to_string(j))) {
          DiagnosticEngine::report(DiagLoc{}, DiagID::ERR_FILE_IO,
                                   "Missing executable trait default definition");
          return false;
        }
      }
    for (size_t i = 0; i < module->Functions.size(); ++i) {
      auto *fn = module->Functions[i].get();
      const bool isOutcomeContractBody =
          fn && fn->GenericParams.empty() && !fn->OutcomeContract.empty();
      if (fn && fn->Body && !isOutcomeContractBody &&
          (!module->HasLocalBodyPolicy ||
           !seen.count("f/" + std::to_string(i)))) {
        DiagnosticEngine::report(
            DiagLoc{}, DiagID::ERR_FILE_IO,
            "Missing executable interface policy or definitions");
        return false;
      }
    }
    for (size_t i = 0; i < module->Impls.size(); ++i) {
      if (!module->Impls[i])
        continue;
      for (size_t j = 0; j < module->Impls[i]->Methods.size(); ++j) {
        auto *method = module->Impls[i]->Methods[j].get();
        const bool isOutcomeContractBody =
            method && module->Impls[i]->GenericParams.empty() &&
            method->GenericParams.empty() && !method->OutcomeContract.empty();
        if (method && method->Body && !isOutcomeContractBody &&
            (!module->HasLocalBodyPolicy ||
             !seen.count("i/" + std::to_string(i) + "/" +
                         std::to_string(j)))) {
          DiagnosticEngine::report(
              DiagLoc{}, DiagID::ERR_FILE_IO,
              "Missing executable interface policy or definitions");
          return false;
        }
      }
    }
  }
  module->IsTrustedSystemModule =
      isWithinRoot(originalTkPath, m_TrustedSystemRoots) ||
      isWithinRoot(canonicalPath, m_TrustedSystemRoots);
  module->ShadowCoordinateKnown = info.ShadowCoordinate.Known;
  module->ShadowCrateId = info.ShadowCoordinate.CrateId;
  module->ShadowLogicalModulePath = info.ShadowCoordinate.LogicalModulePath;
  module->ShadowCoordinateOrigin = info.ShadowCoordinate.Origin;
  module->ShadowCoordinateReason = info.ShadowCoordinate.Reason;
  module->HasBackingObject = finalIsInterface && selectedCachedInterfaceHasBacking;
  module->BackingObjectPath = selectedCachedObjectPath;
#if !defined(__EMSCRIPTEN__)
  // The browser checker validates source programs only. Cache replay and
  // semantic-manifest attestation require native qualification artifacts.
  if (module->HasBackingObject) {
    std::string evidenceReason;
    MemoryEvidenceStatus evidenceStatus = MemoryEvidenceCache::load(
        MemoryEvidenceCache::sidecarPath(resolvedPath),
        selectedCachedObjectPath, meta.SourceHash, Parser::TargetTriple,
        module->TrustedMemorySummaries, evidenceReason);
    module->MemoryEvidenceStatus = toString(evidenceStatus);
    module->MemoryEvidenceReason = evidenceReason;
    auto record = m_ResolutionRecords.find(canonicalPath);
    if (record != m_ResolutionRecords.end()) {
      record->second.MemoryEvidenceStatus = module->MemoryEvidenceStatus;
      record->second.MemoryEvidenceReason = evidenceReason;
    }
  }

  if (m_ValidateSemanticManifestAttestations && finalIsInterface) {
    bool hasBodylessOutcome = false;
    for (const auto &function : module->Functions) {
      if (!function || function->OutcomeContract.empty() || function->Body)
        continue;
      hasBodylessOutcome = true;
      function->HasSemanticManifestAttestationCandidate = true;
    }
    if (hasBodylessOutcome) {
      module->RequiresSemanticManifestAttestation = true;
      std::string attestationReason;
      SemanticManifestAttestationResult attestation;
      SemanticManifestAttestationStatus attestationStatus;
      if (!module->HasBackingObject) {
        attestationStatus = SemanticManifestAttestationStatus::MissingObject;
        attestationReason = "bodyless Outcome interface has no resolver-selected backing object";
      } else if (!module->ShadowCoordinateKnown) {
        attestationStatus = SemanticManifestAttestationStatus::IdentityMismatch;
        attestationReason = "bodyless Outcome interface lacks a resolver-known coordinate";
      } else {
        attestationStatus = SemanticManifestAttestation::loadCandidate(
            SemanticManifestEnvelope::sidecarPath(resolvedPath), code,
            {module->ShadowCrateId, module->ShadowLogicalModulePath},
            Parser::TargetTriple, selectedCachedObjectPath,
            m_SemanticManifestProvenanceDirectory, attestation,
            attestationReason);
      }
      module->SemanticManifestAttestationStatus = toString(attestationStatus);
      module->SemanticManifestAttestationReason = attestationReason;
      if (attestationStatus == SemanticManifestAttestationStatus::Valid)
        module->SemanticManifestAttestationRecords =
            std::move(attestation.CDW1Records);
      auto record = m_ResolutionRecords.find(canonicalPath);
      if (record != m_ResolutionRecords.end()) {
        record->second.SemanticManifestAttestationStatus =
            module->SemanticManifestAttestationStatus;
        record->second.SemanticManifestAttestationReason = attestationReason;
      }
    }
  }
#endif

  // Recursively parse imports
  for (const auto &imp : module->Imports) {
    std::string importPath = imp->PhysicalPath;
    if (importPath.rfind("./", 0) == 0 || importPath.rfind("../", 0) == 0) {
        std::string baseSourcePath = canonicalPath;
        auto recIt = m_ResolutionRecords.find(canonicalPath);
        if (recIt != m_ResolutionRecords.end() && !recIt->second.SourcePath.empty()) {
            baseSourcePath = recIt->second.SourcePath;
        }
        size_t lastSlash = baseSourcePath.find_last_of("/\\");
        std::string parentDir = (lastSlash == std::string::npos) ? "." : baseSourcePath.substr(0, lastSlash);
        importPath = parentDir + "/" + importPath;
    }

    std::vector<std::string> localSearchPaths = m_SearchPaths;
    size_t libPos = resolvedPath.rfind("/lib/");
    if (libPos == std::string::npos) {
        libPos = resolvedPath.rfind("\\lib\\");
    }
    if (libPos != std::string::npos) {
        std::string pkgRoot = resolvedPath.substr(0, libPos);
        localSearchPaths.push_back(pkgRoot);
    }

    std::string subResolved = resolveSourcePath(importPath, localSearchPaths);
    if (!subResolved.empty()) {
        imp->ResolvedPath = PathUtils::canonicalize(subResolved);
    } else {
        imp->ResolvedPath = "";
    }

    std::string actualSubPath;
    if (!parseRecursive(subResolved.empty() ? importPath : subResolved, astModules, "", &actualSubPath)) {
        return false;
    }

    if (!subResolved.empty()) {
        std::string depPath = actualSubPath.empty() ? PathUtils::canonicalize(subResolved) : actualSubPath;
        auto &deps = m_Dependencies[canonicalPath];
        if (std::find(deps.begin(), deps.end(), depPath) == deps.end()) {
            deps.push_back(depPath);
        }
        imp->ResolvedPath = depPath;
    }
  }

  astModules.push_back(std::move(module));
  return true;
}

static std::string calculateFNV1a(const std::string &str) {
    uint64_t hash = 14695981039346656037ULL;
    for (char c : str) {
        hash ^= static_cast<uint8_t>(c);
        hash *= 1099511628211ULL;
    }
    char buf[17];
    snprintf(buf, sizeof(buf), "%016llx", (unsigned long long)hash);
    return std::string(buf);
}

bool ModuleResolver::readTKIMetadata(const std::string &path, TKIMetadata &meta) {
    std::ifstream ifs(path);
    if (!ifs) return false;
    std::string line;
    while (std::getline(ifs, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.rfind("// @meta ", 0) == 0) {
            std::string content = line.substr(9);
            size_t colon = content.find(':');
            if (colon != std::string::npos) {
                std::string key = content.substr(0, colon);
                std::string val = content.substr(colon + 1);
                auto trim = [](std::string &s) {
                    s.erase(0, s.find_first_not_of(" \t"));
                    s.erase(s.find_last_not_of(" \t") + 1);
                };
                trim(key);
                trim(val);
                if (key == "compiler_version") meta.CompilerVersion = val;
                else if (key == "format_version") meta.FormatVersion = val;
                else if (key == "language_epoch") meta.LanguageEpoch = val;
                else if (key == "encap_epoch") meta.EncapEpoch = val;
                else if (key == "replay_surface_hash") meta.ReplaySurfaceHash = val;
                else if (key == "target_triple") meta.TargetTriple = val;
                else if (key == "source_hash") meta.SourceHash = val;
                else if (key == "source_path") meta.SourcePath = val;
                else if (key == "identity_schema_version")
                    meta.IdentitySchemaVersion = val;
                else if (key == "place_yield_abi_schema")
                    meta.PlaceYieldSchemaVersion = val;
                else if (key == "logical_module_path")
                    meta.LogicalModulePath = val;
                else if (key == "resolver_binding_digest")
                    meta.ResolverBindingDigest = val;
                else if (key == "local_body_policy")
                    meta.LocalBodyPolicy = val;
                else if (key == "local_body_definitions")
                    meta.LocalBodyDefinitions = val;
            }
        } else if (line.rfind("//", 0) == 0 || line.empty()) {
            continue;
        } else {
            break;
        }
    }
    return true;
}

TKICacheStatus ModuleResolver::validateTKIMetadata(
    const std::string &path, const std::string &identityPath,
    std::string &reason) {
    TKIMetadata meta;
    if (!readTKIMetadata(path, meta)) {
        reason = "Could not read interface file";
        return TKICacheStatus::ReadError;
    }
    if (meta.CompilerVersion.empty()) {
        reason = "Missing compiler_version metadata";
        return TKICacheStatus::MissingCompilerVersion;
    }
    if (meta.FormatVersion.empty()) {
        reason = "Missing format_version metadata";
        return TKICacheStatus::MissingFormatVersion;
    }
    if (meta.TargetTriple.empty()) {
        reason = "Missing target_triple metadata";
        return TKICacheStatus::MissingTargetTriple;
    }
    if (meta.SourceHash.empty()) {
        reason = "Missing source_hash metadata";
        return TKICacheStatus::MissingSourceHash;
    }
    if (meta.SourceHash != "any" && meta.SourcePath.empty()) {
        reason = "Missing source_path metadata";
        return TKICacheStatus::MissingSourcePath;
    }

    if (meta.CompilerVersion != "any" && meta.CompilerVersion != TOKA_COMPILER_INTERFACE_VERSION) {
        reason = "Compiler version mismatch (expected " + std::string(TOKA_COMPILER_INTERFACE_VERSION) + ", got " + meta.CompilerVersion + ")";
        return TKICacheStatus::CompilerVersionMismatch;
    }
    if (meta.FormatVersion != TOKA_INTERFACE_FORMAT_VERSION) {
        reason = "Interface format version mismatch (expected " + std::string(TOKA_INTERFACE_FORMAT_VERSION) + ", got " + meta.FormatVersion + ")";
        return TKICacheStatus::FormatVersionMismatch;
    }
    if (meta.LanguageEpoch.empty() || meta.LanguageEpoch != getActiveLanguageEpoch()) {
        reason = "Interface language_epoch mismatch (expected " +
                 getActiveLanguageEpoch() + ", got " +
                 (meta.LanguageEpoch.empty() ? "<missing>" : meta.LanguageEpoch) + ")";
        return TKICacheStatus::FormatVersionMismatch;
    }
    if (meta.EncapEpoch.empty() || meta.EncapEpoch != getActiveEncapEpoch()) {
        reason = "Interface encap_epoch mismatch (expected " +
                 getActiveEncapEpoch() + ", got " +
                 (meta.EncapEpoch.empty() ? "<missing>" : meta.EncapEpoch) + ")";
        return TKICacheStatus::FormatVersionMismatch;
    }
    if (meta.ReplaySurfaceHash.empty()) {
        reason = "Missing replay_surface_hash metadata";
        return TKICacheStatus::FormatVersionMismatch;
    }
    {
        std::ifstream interfaceFile(path, std::ios::binary);
        std::string content((std::istreambuf_iterator<char>(interfaceFile)),
                            std::istreambuf_iterator<char>());
        const size_t declarationsBegin = content.find("\n\n");
        if (declarationsBegin == std::string::npos ||
            calculateFNV1a(formatReplaySurfaceHashInput(
                content.substr(declarationsBegin + 2),
                meta.LanguageEpoch, meta.EncapEpoch)) !=
                meta.ReplaySurfaceHash) {
            reason = "Interface replay surface hash mismatch";
            return TKICacheStatus::FormatVersionMismatch;
        }
    }
    if (!meta.LocalBodyPolicy.empty() && meta.LocalBodyPolicy != TOKA_LOCAL_BODY_POLICY) {
        reason = "Unsupported local_body_policy";
        return TKICacheStatus::FormatVersionMismatch;
    }
    if (meta.LocalBodyPolicy.empty() != meta.LocalBodyDefinitions.empty()) {
        reason = "Missing executable interface policy or definitions";
        return TKICacheStatus::FormatVersionMismatch;
    }
    if (meta.IdentitySchemaVersion.empty()) {
        reason = "Missing identity_schema_version metadata";
        return TKICacheStatus::MissingIdentitySchema;
    }
    if (meta.PlaceYieldSchemaVersion.empty()) {
        reason = "Missing place_yield_abi_schema metadata";
        return TKICacheStatus::MissingPlaceYieldSchema;
    }
    if (meta.LogicalModulePath.empty() || meta.ResolverBindingDigest.empty()) {
        reason = "Missing logical_module_path or resolver_binding_digest metadata";
        return TKICacheStatus::MissingModuleIdentity;
    }
    if (meta.IdentitySchemaVersion != "2") {
        reason = "Interface identity schema mismatch (expected 2, got " +
                 meta.IdentitySchemaVersion + ")";
        return TKICacheStatus::InterfaceIdentityMismatch;
    }
    if (meta.PlaceYieldSchemaVersion != TOKA_PLACE_YIELD_ABI_SCHEMA_VERSION) {
        reason = "Place-yield ABI schema mismatch (expected " +
                 std::string(TOKA_PLACE_YIELD_ABI_SCHEMA_VERSION) +
                 ", got " + meta.PlaceYieldSchemaVersion + ")";
        return TKICacheStatus::PlaceYieldSchemaMismatch;
    }
    ShadowModuleCoordinate coordinate = deriveShadowCoordinate(
        PathUtils::canonicalize(identityPath));
    const std::string expectedPath = coordinate.Known
        ? coordinate.LogicalModulePath
        : "unbound";
    const std::string expectedDigest = coordinate.Known
        ? calculateFNV1a("toka-tki-v2|" + coordinate.CrateId + "|" +
                         coordinate.LogicalModulePath)
        : "unbound";
    if (meta.LogicalModulePath != expectedPath ||
        meta.ResolverBindingDigest != expectedDigest) {
        reason = "Interface resolver identity does not match the resolved module";
        return TKICacheStatus::InterfaceIdentityMismatch;
    }
    if (meta.TargetTriple != "any" && meta.TargetTriple != Parser::TargetTriple) {
        reason = "Target triple mismatch (expected " + Parser::TargetTriple + ", got " + meta.TargetTriple + ")";
        return TKICacheStatus::TargetTripleMismatch;
    }

    // Check source hash if corresponding .tk file exists
    if (meta.SourceHash != "any") {
        std::string tkPath = meta.SourcePath;
        if (tkPath.empty()) {
            tkPath = path;
            if (tkPath.length() >= 4 && tkPath.substr(tkPath.length() - 4) == ".tki") {
                tkPath.replace(tkPath.length() - 4, 4, ".tk");
            }
        }
        std::ifstream tkFile(tkPath, std::ios::binary);
        if (tkFile.good()) {
            std::string content((std::istreambuf_iterator<char>(tkFile)), std::istreambuf_iterator<char>());
            std::string currentHash = calculateFNV1a(content);
            if (meta.SourceHash != currentHash) {
                reason = "Source file has changed (hash mismatch)";
                return TKICacheStatus::SourceHashMismatch;
            }
        }
    }
    return TKICacheStatus::Ok;
}

void ModuleResolver::setProvidedObjects(const std::vector<std::string> &objs) {
    for (const auto &obj : objs) {
        m_ProvidedObjects.insert(PathUtils::canonicalize(obj));
    }
}

void ModuleResolver::setSourceOverrides(
    std::map<std::string, std::string> overrides) {
    m_SourceOverrides.clear();
    for (auto &[path, content] : overrides) {
        m_SourceOverrides[PathUtils::canonicalize(path)] = std::move(content);
    }
}

} // namespace toka
