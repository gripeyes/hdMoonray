// Copyright 2026 DreamWorks Animation LLC
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <pxr/pxr.h>
#include <pxr/usdImaging/usdImaging/apiSchemaAdapter.h>

PXR_NAMESPACE_OPEN_SCOPE

/// Tells Hydra that a light or light filter changed when one of its "moonray:"
/// properties changes. The UsdLux adapters only do this for UsdLux properties.
///
/// This is a keyless adapter, so it applies to every prim.
class MoonrayLightAttributesAdapter : public UsdImagingAPISchemaAdapter
{
public:
    HdDataSourceLocatorSet InvalidateImagingSubprim(
        UsdPrim const& prim,
        TfToken const& subprim,
        TfToken const& appliedInstanceName,
        TfTokenVector const& properties,
        UsdImagingPropertyInvalidationType invalidationType) override;
};

PXR_NAMESPACE_CLOSE_SCOPE
