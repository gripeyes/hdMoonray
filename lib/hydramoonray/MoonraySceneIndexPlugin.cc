// Copyright 2026 DreamWorks Animation LLC
// SPDX-License-Identifier: Apache-2.0

#include "MoonraySceneIndexPlugin.h"
#include <pxr/imaging/hd/meshSchema.h>
#include <pxr/imaging/hd/overlayContainerDataSource.h>
#include <pxr/imaging/hd/retainedDataSource.h>
#include <pxr/imaging/hd/sceneIndexPluginRegistry.h>
#include <pxr/imaging/hd/tokens.h>
#include <pxr/imaging/hd/dependencyForwardingSceneIndex.h>
#include <pxr/imaging/hdsi/implicitSurfaceSceneIndex.h>
#include <pxr/imaging/hdsi/lightLinkingSceneIndex.h>

PXR_NAMESPACE_OPEN_SCOPE

namespace {

class PreserveImplicitSidedness final : public HdSingleInputFilteringSceneIndexBase
{
public:
    PreserveImplicitSidedness(const HdSceneIndexBaseRefPtr &source,
                              const HdContainerDataSourceHandle &inputArgs)
        : HdSingleInputFilteringSceneIndexBase(
              HdsiImplicitSurfaceSceneIndex::New(source, inputArgs)),
          mSource(source)
    {
    }

    HdSceneIndexPrim GetPrim(const SdfPath &path) const override
    {
        HdSceneIndexPrim prim = _GetInputSceneIndex()->GetPrim(path);
        if (prim.primType != HdPrimTypeTokens->mesh) return prim;

        const HdSceneIndexPrim source = mSource->GetPrim(path);
        const TfToken &type = source.primType;
        if (type != HdPrimTypeTokens->sphere && type != HdPrimTypeTokens->cube &&
            type != HdPrimTypeTokens->cone && type != HdPrimTypeTokens->cylinder &&
            type != HdPrimTypeTokens->capsule) return prim;

        // The tessellator installs its own default for mesh.doubleSided. Restore
        // a source opinion when the client provides one in that same schema.
        const auto sidedness = HdMeshSchema::GetFromParent(source.dataSource).GetDoubleSided();
        if (sidedness) {
            prim.dataSource = HdOverlayContainerDataSource::New(
                HdRetainedContainerDataSource::New(
                    HdMeshSchema::GetSchemaToken(),
                    HdMeshSchema::Builder().SetDoubleSided(sidedness).Build()),
                prim.dataSource);
        }
        return prim;
    }

    SdfPathVector GetChildPrimPaths(const SdfPath &path) const override
    {
        return _GetInputSceneIndex()->GetChildPrimPaths(path);
    }

protected:
    void _PrimsAdded(const HdSceneIndexBase &, const HdSceneIndexObserver::AddedPrimEntries &entries) override
    {
        _SendPrimsAdded(entries);
    }

    void _PrimsRemoved(const HdSceneIndexBase &, const HdSceneIndexObserver::RemovedPrimEntries &entries) override
    {
        _SendPrimsRemoved(entries);
    }

    void _PrimsDirtied(const HdSceneIndexBase &, const HdSceneIndexObserver::DirtiedPrimEntries &entries) override
    {
        _SendPrimsDirtied(entries);
    }

private:
    HdSceneIndexBaseRefPtr mSource;
};

} // namespace

TF_DEFINE_PRIVATE_TOKENS(
    _tokens,
    ((sceneIndexPluginName, "MoonraySceneIndexPlugin"))
);

TF_REGISTRY_FUNCTION_WITH_TAG(TfType, MoonraySceneIndexPlugin)
{
    HdSceneIndexPluginRegistry::Define<MoonraySceneIndexPlugin>();
}

TF_REGISTRY_FUNCTION_WITH_TAG(HdSceneIndexPlugin, MoonraySceneIndexPlugin)
{
    const HdSceneIndexPluginRegistry::InsertionPhase insertionPhase = 0;

    // convert all implicit geometry to meshes
    HdDataSourceBaseHandle const toMesh =
        HdRetainedTypedSampledDataSource<TfToken>::New(
            HdsiImplicitSurfaceSceneIndexTokens->toMesh);

    HdContainerDataSourceHandle const inputArgs =
        HdRetainedContainerDataSource::New(
            HdPrimTypeTokens->sphere, toMesh,
            HdPrimTypeTokens->cube, toMesh,
            HdPrimTypeTokens->cone, toMesh,
            HdPrimTypeTokens->cylinder, toMesh,
            HdPrimTypeTokens->capsule, toMesh,
            HdPrimTypeTokens->plane, toMesh);

    // The display names of the renderers in their plugInfo.json files
    for (const char* renderer : {"Moonray", "Moonray (debug)"}) {
        HdSceneIndexPluginRegistry::GetInstance().RegisterSceneIndexForRenderer(
            renderer,
            _tokens->sceneIndexPluginName,
            inputArgs,
            insertionPhase,
            HdSceneIndexPluginRegistry::InsertionOrderAtStart);
    }
}

HdSceneIndexBaseRefPtr
MoonraySceneIndexPlugin::_AppendSceneIndex(
    const HdSceneIndexBaseRefPtr &inputScene,
    const HdContainerDataSourceHandle &inputArgs)
{
    return HdDependencyForwardingSceneIndex::New(
            HdsiLightLinkingSceneIndex::New(
                    TfCreateRefPtr(new PreserveImplicitSidedness(inputScene, inputArgs)),
                HdContainerDataSourceHandle()));
}

PXR_NAMESPACE_CLOSE_SCOPE
