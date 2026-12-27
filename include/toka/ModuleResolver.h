#ifndef TOKA_MODULE_RESOLVER_H
#define TOKA_MODULE_RESOLVER_H

#include "toka/Parser.h"
#include "toka/SourceManager.h"
#include <string>
#include <vector>
#include <set>
#include <map>
#include <memory>

namespace toka {

enum class TKICacheStatus {
    Ok,
    ReadError,
    MissingCompilerVersion,
    MissingFormatVersion,
    MissingTargetTriple,
    MissingSourceHash,
    MissingSourcePath,
    MissingIdentitySchema,
    MissingPlaceYieldSchema,
    MissingModuleIdentity,
    InterfaceIdentityMismatch,
    PlaceYieldSchemaMismatch,
    CompilerVersionMismatch,
    FormatVersionMismatch,
    TargetTripleMismatch,
    SourceHashMismatch
};

struct TKIMetadata {
    std::string CompilerVersion;
    std::string FormatVersion;
    std::string LanguageEpoch;
    std::string EncapEpoch;
    std::string ReplaySurfaceHash;
    std::string TargetTriple;
    std::string SourceHash;
    std::string SourcePath;
    std::string IdentitySchemaVersion;
    std::string PlaceYieldSchemaVersion;
    std::string LogicalModulePath;
    std::string ResolverBindingDigest;
    std::string LocalBodyPolicy;
    std::string LocalBodyDefinitions;
};

// Slice 0 only: this coordinate is observational metadata.  It must not be
// consulted by legacy visibility, type, cache, or lowering decisions.
struct ShadowModuleCoordinate {
    bool Known = false;
    std::string CrateId;
    std::string LogicalModulePath;
    std::string Origin;
    std::string Reason;
};

struct ModuleResolutionInfo {
    std::string CanonicalPath;
    bool IsInterface;
    bool FallbackTriggered;
    TKICacheStatus CacheStatus;
    std::string CacheStatusReason;
    std::string SourceHash;
    std::string ContentHash;
    std::string ReplaySurfaceHash;
    std::string SourcePath;
    std::string MemoryEvidenceStatus;
    std::string MemoryEvidenceReason;
    std::string SemanticManifestAttestationStatus;
    std::string SemanticManifestAttestationReason;
    ShadowModuleCoordinate ShadowCoordinate;
};

class ModuleResolver {
public:
    ModuleResolver(SourceManager &sm,
                   std::vector<std::string> searchPaths,
                   std::map<std::string, std::string> pkgMap = {},
                   bool preferSource = false,
                   std::vector<std::string> trustedSystemRoots = {},
                   std::map<std::string, std::string> packageNodeIds = {},
                   std::string workspaceNodeId = "",
                   std::string workspaceRoot = "",
                   std::string toolchainNodeId = "",
                   bool validateSemanticManifestAttestations = false,
                   std::string semanticManifestProvenanceDirectory = "");

    // Parse the entry file and all imports recursively.
    // If overrideSourceCode is non-empty, the entry file content is taken from it (used in playground).
    bool resolveAndParse(const std::string &rawFilename,
                         std::vector<std::unique_ptr<Module>> &astModules,
                         const std::string &overrideSourceCode = "",
                         bool accumulate = false);

    // Get the recorded module dependencies
    const std::map<std::string, std::vector<std::string>>& getDependencies() const {
        return m_Dependencies;
    }

    const std::map<std::string, ModuleResolutionInfo>& getResolutionRecords() const {
        return m_ResolutionRecords;
    }

    const std::vector<std::string>& getRoots() const {
        return m_Roots;
    }

    void setProvidedObjects(const std::vector<std::string> &objs);

    void setSourceOverrides(std::map<std::string, std::string> overrides);
    void setVersionedSources(bool enabled) { m_VersionedSources = enabled; }
    void setSkippedModules(std::set<std::string> modules) {
        m_SkippedModules = std::move(modules);
    }

private:
    SourceManager &m_SourceManager;
    std::vector<std::string> m_SearchPaths;
    std::map<std::string, std::string> m_PkgMap;
    std::map<std::string, std::string> m_PackageNodeIds;
    bool m_PreferSource;
    bool m_UseBuildCache;
    std::vector<std::string> m_TrustedSystemRoots;
    std::string m_WorkspaceNodeId;
    std::string m_WorkspaceRoot;
    std::string m_ToolchainNodeId;
    bool m_ValidateSemanticManifestAttestations = false;
    std::string m_SemanticManifestProvenanceDirectory;
    std::vector<std::string> m_Roots;
    std::map<std::string, std::string> m_SourceOverrides;
    bool m_VersionedSources = false;
    std::set<std::string> m_SkippedModules;

    std::set<std::string> m_ProvidedObjects;
    std::set<std::string> m_Visited;
    std::vector<std::string> m_RecursionStack;
    std::map<std::string, std::vector<std::string>> m_Dependencies;
    std::map<std::string, ModuleResolutionInfo> m_ResolutionRecords;
    std::map<std::string, std::set<std::string>> m_ResolvedPackageAliases;

    // Helper to search and resolve rawFilename to a lexically normalized path.
    // Returns empty string if not found.
    std::string resolveSourcePath(const std::string &rawFilename,
                                   const std::vector<std::string> &activeSearchPaths);

    // Recursively resolve imports and build AST.
    bool parseRecursive(const std::string &filename,
                        std::vector<std::unique_ptr<Module>> &astModules,
                        const std::string &overrideSourceCode,
                        std::string *outActualPath = nullptr);

    // Helper to read and validate metadata from a .tki file
    bool readTKIMetadata(const std::string &path, TKIMetadata &meta);
    TKICacheStatus validateTKIMetadata(const std::string &path,
                                       const std::string &identityPath,
                                       std::string &reason);
    ShadowModuleCoordinate deriveShadowCoordinate(const std::string &canonicalPath) const;
};

} // namespace toka

#endif // TOKA_MODULE_RESOLVER_H
