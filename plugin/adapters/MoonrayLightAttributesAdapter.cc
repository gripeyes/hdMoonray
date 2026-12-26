// Copyright 2026 DreamWorks Animation LLC
// SPDX-License-Identifier: Apache-2.0

#include "MoonrayLightAttributesAdapter.h"

#include <pxr/base/tf/stringUtils.h>
#include <pxr/imaging/hd/lightSchema.h>
#include <pxr/usd/usd/prim.h>
#include <pxr/usd/usdLux/lightAPI.h>
#include <pxr/usd/usdLux/lightFilter.h>

PXR_NAMESPACE_OPEN_SCOPE

TF_REGISTRY_FUNCTION(TfType)
{
    typedef MoonrayLightAttributesAdapter Adapter;
    TfType t = TfType::Define<Adapter, TfType::Bases<UsdImagingAPISchemaAdapter> >();
    t.SetFactory<UsdImagingAPISchemaAdapterFactory<Adapter> >();
}

HdDataSourceLocatorSet
MoonrayLightAttributesAdapter::InvalidateImagingSubprim(
    UsdPrim const& prim,
    TfToken const& subprim,
    TfToken const& appliedInstanceName,
    TfTokenVector const& properties,
    UsdImagingPropertyInvalidationType invalidationType)
{
    if (!subprim.IsEmpty() ||
        !(prim.HasAPI<UsdLuxLightAPI>() || prim.IsA<UsdLuxLightFilter>())) {
        return HdDataSourceLocatorSet();
    }
    for (const TfToken& property : properties) {
        if (TfStringStartsWith(property, "moonray:") ||
            property == UsdLuxTokens->lightFilterShaderId) {
            return HdLightSchema::GetDefaultLocator();
        }
    }
    return HdDataSourceLocatorSet();
}

PXR_NAMESPACE_CLOSE_SCOPE
