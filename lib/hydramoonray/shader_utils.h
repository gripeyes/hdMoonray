// Copyright 2023-2026 DreamWorks Animation LLC
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "MoonrayObject.h"
#include <pxr/usd/sdf/path.h>
#include <pxr/imaging/hd/material.h>
#include <pxr/imaging/hd/materialSchema.h>
#include <pxr/imaging/hd/sceneDelegate.h>
#include <string>

namespace hdMoonray {

class HdMoonray_RenderDelegate;

// Return the native AttributeMap mode for legacy default-map P/N requests, or
// -1 when the authored parameters should be used unchanged.
int reservedAttributeMapMode(const pxr::HdMaterialNode& node);

// Name of the MoonRay shader class for a material node.
std::string moonrayShaderClass(const pxr::TfToken& identifier);

// Read the file metadata for the image node represented in the legacy network.
pxr::TfToken materialXFileColorSpace(const pxr::HdMaterialSchema& material,
                                    const pxr::SdfPath& materialId,
                                    const pxr::HdMaterialNode& node,
                                    const pxr::TfToken& preferredContext);

// Get the network for the given terminal from the material resource
// associated with id, and create corresponding SceneObjects
MoonrayObject 
getTerminal(const pxr::SdfPath& id, 
            const std::string& terminalName, 
            HdMoonray_RenderDelegate&, pxr::HdSceneDelegate*);

// This is a bit of a hack, used to support texture maps in MoonrayLightFilter
// it is intended to get a single node connected to a given parameter
MoonrayObject
getNodeByConnection(const pxr::SdfPath& id, 
                    const std::string& paramName,
                    HdMoonray_RenderDelegate&, pxr::HdSceneDelegate*);

// Read the terminal node authored by UsdLuxPluginLightFilter.  Houdini's
// Light Filter Library represents third-party filters as a material network
// whose identifier is the renderer class and whose inputs are node parameters.
pxr::TfToken
getTerminalNodeIdentifier(const pxr::SdfPath& id,
                          const std::string& terminalName,
                          pxr::HdSceneDelegate* sceneDelegate);

pxr::VtValue
getTerminalNodeParameter(const pxr::SdfPath& id,
                         const std::string& terminalName,
                         const pxr::TfToken& parameterName,
                         pxr::HdSceneDelegate* sceneDelegate);

}
