// SPDX-License-Identifier: Apache-2.0
#include <algorithm>

#include <pxr/base/tf/registryManager.h>
#include <pxr/imaging/hd/meshSchema.h>
#include <pxr/imaging/hd/retainedDataSource.h>
#include <pxr/usd/usd/prim.h>
#include <pxr/usd/usdGeom/gprim.h>
#include <pxr/usd/usdGeom/tokens.h>
#include <pxr/usdImaging/usdImaging/apiSchemaAdapter.h>
#include <pxr/usdImaging/usdImaging/dataSourceStageGlobals.h>

PXR_NAMESPACE_OPEN_SCOPE

namespace {

bool IsSupportedImplicit(const UsdPrim& prim, const TfToken& subprim)
{
    if (!subprim.IsEmpty()) return false;
    static const TfToken sphere("Sphere"), cube("Cube"), cone("Cone");
    static const TfToken cylinder("Cylinder"), capsule("Capsule");
    return prim.IsInFamily(sphere) || prim.IsInFamily(cube) ||
           prim.IsInFamily(cone) || prim.IsInFamily(cylinder) ||
           prim.IsInFamily(capsule);
}

class ImplicitSidednessDataSource final : public HdBoolDataSource
{
public:
    HD_DECLARE_DATASOURCE(ImplicitSidednessDataSource);

    bool GetTypedValue(Time) override
    {
        if (mAttribute.ValueMightBeTimeVarying()) {
            mStageGlobals.FlagAsTimeVarying(mAttribute.GetPrimPath(),
                                            HdMeshSchema::GetDoubleSidedLocator());
        }
        // Resolve through UsdAttribute so the cached source sees a first
        // opinion, a ValueBlock, and a return to the schema fallback.
        bool doubleSided = false;
        mAttribute.Get(&doubleSided, mStageGlobals.GetTime());
        return doubleSided;
    }

    VtValue GetValue(Time shutterOffset) override
    {
        return VtValue(GetTypedValue(shutterOffset));
    }

    bool GetContributingSampleTimesForInterval(Time, Time, std::vector<Time>*) override
    {
        // USD doubleSided is uniform and Hydra reads one value per frame.
        return false;
    }

private:
    ImplicitSidednessDataSource(const UsdAttribute& attribute,
                                const UsdImagingDataSourceStageGlobals& stageGlobals)
        : mAttribute(attribute), mStageGlobals(stageGlobals)
    {
    }

    UsdAttribute mAttribute;
    const UsdImagingDataSourceStageGlobals& mStageGlobals;
};

} // namespace

class MoonrayImplicitSidednessAdapter final : public UsdImagingAPISchemaAdapter
{
public:
    HdContainerDataSourceHandle GetImagingSubprimData(
        const UsdPrim& prim, const TfToken& subprim, const TfToken&,
        const UsdImagingDataSourceStageGlobals& stageGlobals) override
    {
        if (!IsSupportedImplicit(prim, subprim)) return {};
        const auto attr = UsdGeomGprim(prim).GetDoubleSidedAttr();
        // Keep the data source present when the first opinion is added to a
        // prim already cached by the scene-index chain.
        return HdRetainedContainerDataSource::New(
            HdMeshSchema::GetSchemaToken(),
            HdMeshSchema::Builder().SetDoubleSided(
                ImplicitSidednessDataSource::New(attr, stageGlobals)).Build());
    }

    HdDataSourceLocatorSet InvalidateImagingSubprim(
        const UsdPrim& prim, const TfToken& subprim, const TfToken&,
        const TfTokenVector& properties, UsdImagingPropertyInvalidationType) override
    {
        if (std::find(properties.begin(), properties.end(), UsdGeomTokens->doubleSided)
                != properties.end() && IsSupportedImplicit(prim, subprim)) {
            return {HdMeshSchema::GetDoubleSidedLocator()};
        }
        return {};
    }
};

TF_REGISTRY_FUNCTION(TfType)
{
    TfType::Define<MoonrayImplicitSidednessAdapter, TfType::Bases<UsdImagingAPISchemaAdapter>>()
        .SetFactory<UsdImagingAPISchemaAdapterFactory<MoonrayImplicitSidednessAdapter>>();
}

PXR_NAMESPACE_CLOSE_SCOPE
