// Copyright 2023-2026 DreamWorks Animation LLC
// SPDX-License-Identifier: Apache-2.0

#include "shader_utils.h"
#include "renderDelegate.h"
#include "ValueConverter.h"
#include "light.h"
#include "shader_utils.h"

#include <pxr/imaging/hd/material.h>
#include <pxr/imaging/hd/materialSchema.h>
#include <pxr/imaging/hd/materialNodeSchema.h>
#include <pxr/imaging/hd/materialNodeParameterSchema.h>
#include <pxr/imaging/hd/renderIndex.h>
#include <pxr/usd/sdf/assetPath.h>
#include <unordered_map>

// turn this on to use a proxy SwitchMaterial for terminals, 
// so that assignments remain valid even if the material network is modified
// #define USE_PROXY_TERMINAL 1

using namespace pxr;
using namespace hdMoonray;
namespace {

const std::string rdlClassSwitchMaterial("SwitchMaterial");
const std::string rdlAttrSwitchChoice("choice");
const std::string rdlAttrSwitchMaterial0("material0");

} // namespace

namespace hdMoonray {

int
reservedAttributeMapMode(const HdMaterialNode& node)
{
    if (node.identifier != TfToken("AttributeMap") ||
        node.parameters.find(TfToken("map_type")) != node.parameters.end()) {
        return -1;
    }

    const auto nameIt = node.parameters.find(TfToken("primitive_attribute_name"));
    if (nameIt == node.parameters.end() ||
        !nameIt->second.IsHolding<std::string>()) {
        return -1;
    }

    const std::string& name = nameIt->second.UncheckedGet<std::string>();
    if (name == "P") return 1;
    if (name == "N") return 3;
    return -1;
}

} // namespace hdMoonray

namespace {

// P and N are reserved geometric properties in USD. Older Houdini MoonRay
// networks commonly authored them as AttributeMap primitive-attribute names
// while leaving map_type at its default. Treat that legacy form as the native
// position/normal modes so typed keys named P or N cannot collide with the
// mesh's built-in geometry data.
void
applyReservedAttributeMapMode(MoonrayObject& shaderObj, const HdMaterialNode& node)
{
    const int mode = reservedAttributeMapMode(node);
    if (mode >= 0) shaderObj.set("map_type", mode);
}

// get an object attribute from a parameter value,
// depending on the interface type of the attribute.
// There is no way to directly specify an object parameter value in UsdShade,
// so we have to use a string path and look up the object.
MoonrayObject
getObjectAttributeValue(
    const MoonrayAttribute& attribute,
    const VtValue& val, 
    HdMoonray_RenderDelegate& renderDelegate,
    HdSceneDelegate *sceneDelegate)
{
    // LightSet RDL attributes are set from a list of light paths in USD.
    if (attribute.hasInterfaceType(hdMoonray::MoonrayAttribute::InterfaceType::INTERFACE_LIGHTSET) &&
        val.IsHolding<VtStringArray>()) {
            std::set<MoonrayObject> lights;
            VtStringArray strings = val.UncheckedGet<VtStringArray>();
            for (std::string s : strings) {
                SdfPath lightPath(s);
                hdMoonray::MoonrayObject rdlLight = hdMoonray::HdMoonray_Light::lightForMaterialLink(sceneDelegate, lightPath);
                if (rdlLight.isValid()) {
                    lights.insert(rdlLight);
                }
            }
            return renderDelegate.scene().getLightSet(lights);
    }
    return MoonrayObject();
}

// lookup for node connections
// attrname -> path of the connected node
using Connections = std::unordered_map<std::string, SdfPath>;

// Houdini 22 delivers parameter color-space metadata through the Hydra 2
// material scene-index schema.  HdMaterialNetworkMap, which this delegate
// still uses for topology, does not retain that field, so read it alongside
// the legacy network instead of discarding authored metadata.
static HdMaterialSchema
getMaterialSchema(HdSceneDelegate* sceneDelegate, const SdfPath& materialId)
{
    if (!sceneDelegate) return HdMaterialSchema(nullptr);
    const auto sceneIndex = sceneDelegate->GetRenderIndex().GetTerminalSceneIndex();
    if (!sceneIndex) return HdMaterialSchema(nullptr);
    return HdMaterialSchema::GetFromParent(sceneIndex->GetPrim(materialId).dataSource);
}

TfToken
getNodeParameterColorSpace(HdSceneDelegate* sceneDelegate,
                           const SdfPath& materialId,
                           const SdfPath& nodePath,
                           const TfToken& parameterName)
{
    const auto material = getMaterialSchema(sceneDelegate, materialId);
    if (!material.IsDefined()) return TfToken();

    const TfToken candidates[] = {
        TfToken(nodePath.MakeRelativePath(materialId).GetString()),
        nodePath.GetNameToken(),
        TfToken(nodePath.GetString())
    };

    TfTokenVector contexts = material.GetRenderContexts();
    contexts.push_back(HdMaterialSchemaTokens->universalRenderContext);
    for (const TfToken& context : contexts) {
        const HdMaterialNodeContainerSchema nodes =
            material.GetMaterialNetwork(context).GetNodes();
        for (const TfToken& candidate : candidates) {
            if (candidate.IsEmpty()) continue;
            const HdMaterialNodeSchema node = nodes.Get(candidate);
            if (!node.IsDefined()) continue;
            const HdMaterialNodeParameterSchema parameter =
                node.GetParameters().Get(parameterName);
            if (HdTokenDataSourceHandle colorSpace = parameter.GetColorSpace()) {
                return colorSpace->GetTypedValue(0.0f);
            }
        }
    }
    return TfToken();
}

// The parameter metadata is separate from the legacy network map.
static bool
useMaterialXFileColorSpace(const TfToken& identifier)
{
    const auto& id = identifier.GetString();
    return id.find("ND_image_") == 0 || id.find("ND_tiledimage_") == 0 ||
           id.find("ND_hextiledimage_") == 0;
}

} // namespace

namespace hdMoonray {

TfToken
materialXFileColorSpace(const HdMaterialSchema& material,
                        const SdfPath& materialId,
                        const HdMaterialNode& node,
                        const TfToken& preferredContext)
{
    static const TfToken file("file");
    const auto input = node.parameters.find(file);
    if (!material.IsDefined() || !useMaterialXFileColorSpace(node.identifier) ||
        input == node.parameters.end() || node.path.IsEmpty()) return {};

    const auto assetPath = [](const VtValue& value) -> SdfAssetPath {
        if (value.IsHolding<SdfAssetPath>()) return value.UncheckedGet<SdfAssetPath>();
        if (value.IsHolding<std::string>()) return SdfAssetPath(value.UncheckedGet<std::string>());
        return {};
    };
    const SdfAssetPath filename = assetPath(input->second);
    if (filename.GetAssetPath().empty()) return {};

    const SdfPath absolute = node.path.MakeAbsolutePath(materialId);
    const TfToken candidates[] = {absolute.MakeRelativePath(materialId).GetToken(), absolute.GetToken()};
    auto fromContext = [&](const TfToken& context) -> TfToken {
        const auto nodes = material.GetMaterialNetwork(context).GetNodes();
        for (const TfToken& path : candidates) {
            const auto shader = nodes.Get(path);
            const auto identifier = shader.GetNodeIdentifier();
            const auto contextIds = shader.GetRenderContextNodeIdentifiers();
            const auto contextId = contextIds ? HdTokenDataSource::Cast(contextIds->Get(context)) : nullptr;
            const auto selectedId = contextId ? contextId : identifier;
            if (!selectedId || selectedId->GetTypedValue(0.f) != node.identifier) continue;

            const auto parameter = shader.GetParameters().Get(file);
            const auto value = parameter.GetValue();
            const auto space = parameter.GetColorSpace();
            if (value && space) {
                const SdfAssetPath candidate = assetPath(value->GetValue(0.f));
                if (candidate.GetAssetPath() != filename.GetAssetPath()) continue;
                if (!candidate.GetResolvedPath().empty() && !filename.GetResolvedPath().empty() &&
                    candidate.GetResolvedPath() != filename.GetResolvedPath()) continue;
                const TfToken authored = space->GetTypedValue(0.f);
                if (!authored.IsEmpty()) return authored;
            }
        }
        return {};
    };

    if (const TfToken authored = fromContext(preferredContext); !authored.IsEmpty()) return authored;
    for (const TfToken& context : material.GetRenderContexts()) {
        if (context == preferredContext) continue;
        if (const TfToken authored = fromContext(context); !authored.IsEmpty()) return authored;
    }
    if (preferredContext != HdMaterialSchemaTokens->universalRenderContext) {
        return fromContext(HdMaterialSchemaTokens->universalRenderContext);
    }
    return {};
}

std::string
moonrayShaderClass(const TfToken& identifier)
{
    // These MaterialX nodes are MoonRay's own USD readers under another name
    static const std::unordered_map<std::string, std::string> classes = {
        {"ND_UsdPrimvarReader_float", "UsdPrimvarReader_float"},
        {"ND_UsdPrimvarReader_integer", "UsdPrimvarReader_int"},
        {"ND_UsdPrimvarReader_vector2", "UsdPrimvarReader_float2"},
        {"ND_UsdPrimvarReader_vector3", "UsdPrimvarReader_float3"},
    };
    const auto it = classes.find(identifier.GetString());
    return it == classes.end() ? identifier.GetString() : it->second;
}

} // namespace hdMoonray

namespace {

// construct a Moonray shader SceneObject from a HdMaterialNode, and set its parameters
MoonrayObject
makeMoonrayShader(
    HdMoonray_RenderDelegate& renderDelegate,
    HdSceneDelegate *sceneDelegate,
    const HdMaterialNode& node,
    const Connections& connections,
    const SdfPath& materialId,
    const SdfPath& nodeId) 
{
    MoonrayObject shaderObj = renderDelegate.scene().create(moonrayShaderClass(node.identifier), nodeId);
    if (shaderObj.isValid()) {
        try {
            UpdateGuard guard(shaderObj); 
            for (auto attrIt = shaderObj.beginAttributes(); attrIt != shaderObj.endAttributes(); ++attrIt) {
                const std::string& attrName = (*attrIt).name();
                // check first for a connection
                auto connIt = connections.find(attrName);
                if (connIt != connections.end()) {
                    MoonrayObject input = renderDelegate.scene().getObject(connIt->second);
                    (*attrIt).set(input);
                    continue;
                }

                // if no connection, look for a direct value in the node parameters
                (*attrIt).bind(MoonrayObject());

                if (attrName == "source_color_space" && useMaterialXFileColorSpace(node.identifier)) {
                    const auto space = materialXFileColorSpace(getMaterialSchema(sceneDelegate, materialId),
                         materialId, node, renderDelegate.GetMaterialNetworkSelector());
                    if (!space.IsEmpty()) {
                        (*attrIt).set(space.GetString());
                        continue;
                    }
                }
                auto valIt = node.parameters.find(TfToken(attrName));
                if (valIt != node.parameters.end()) {
                    // Object valued RDL attributes are handled specially.
                    if ((*attrIt).type() == MoonrayAttribute::Type::TYPE_SCENE_OBJECT) {
                        MoonrayObject obj = getObjectAttributeValue(*attrIt, valIt->second, renderDelegate, sceneDelegate);
                        (*attrIt).set(obj);
                    } else {
                        (*attrIt).setColorManaged(
                            valIt->second,
                            &renderDelegate.colorManagement(),
                            getNodeParameterColorSpace(sceneDelegate, materialId,
                                                       node.path, valIt->first));
                    }
                } else {
                    (*attrIt).setToDefault();
                }
            }
            applyReservedAttributeMapMode(shaderObj, node);
        } catch (const std::exception& e) {
            Logger::error(node.path, ": ", e.what());
            return MoonrayObject();
        }
    }
    return shaderObj;
}

// helper for getTerminalInternal
std::string
getNodeWithChannelName(const std::string& nodePath,
                       const std::string& channelName)
{
    return nodePath + std::string(".") + channelName;
}

}

namespace hdMoonray {

    void dumpMaterialNetworkMap(const HdMaterialNetworkMap& networkmap);

namespace {

const HdMaterialNode*
getTerminalNode(const SdfPath& id,
                const std::string& terminalName,
                const HdMaterialNetworkMap& networkmap)
{
    auto networkIt = networkmap.map.find(TfToken(terminalName));
    if (networkIt == networkmap.map.end() || networkIt->second.nodes.empty()) {
        return nullptr;
    }

    const HdMaterialNetwork& network = networkIt->second;
    for (auto nodeIt = network.nodes.rbegin(); nodeIt != network.nodes.rend(); ++nodeIt) {
        if (nodeIt->path == id || nodeIt->path.MakeAbsolutePath(id) == id) {
            return &*nodeIt;
        }
    }
    // Hydra orders the terminal after any upstream pattern nodes.
    return &network.nodes.back();
}

} // namespace

TfToken
getTerminalNodeIdentifier(const SdfPath& id,
                          const std::string& terminalName,
                          HdSceneDelegate* sceneDelegate)
{
    VtValue resource = sceneDelegate->GetMaterialResource(id);
    if (!resource.IsHolding<HdMaterialNetworkMap>()) {
        return TfToken();
    }
    const HdMaterialNode* node = getTerminalNode(
        id, terminalName, resource.UncheckedGet<HdMaterialNetworkMap>());
    return node ? node->identifier : TfToken();
}

VtValue
getTerminalNodeParameter(const SdfPath& id,
                         const std::string& terminalName,
                         const TfToken& parameterName,
                         HdSceneDelegate* sceneDelegate)
{
    VtValue resource = sceneDelegate->GetMaterialResource(id);
    if (!resource.IsHolding<HdMaterialNetworkMap>()) {
        return VtValue();
    }
    const HdMaterialNode* node = getTerminalNode(
        id, terminalName, resource.UncheckedGet<HdMaterialNetworkMap>());
    if (!node) {
        return VtValue();
    }
    auto parameterIt = node->parameters.find(parameterName);
    return parameterIt == node->parameters.end() ? VtValue() : parameterIt->second;
}

MoonrayObject
getTerminalInternal(const SdfPath& id, 
            const std::string& terminalName, 
            HdMoonray_RenderDelegate& renderDelegate, 
            HdSceneDelegate* sceneDelegate)
{
    VtValue resource = sceneDelegate->GetMaterialResource(id);
    if (!resource.IsHolding<HdMaterialNetworkMap>()) {
        return MoonrayObject();
    }
    const HdMaterialNetworkMap& networkmap = resource.UncheckedGet<HdMaterialNetworkMap>();
    auto iter = networkmap.map.find(TfToken(terminalName));
    if (iter == networkmap.map.end()) {
        return MoonrayObject();
    }

    const HdMaterialNetwork & network = iter->second;

    // collect the connections for lookup by output node and output attribute name
    // (HDM-424 : we want to avoid marking the bindings dirty by clearing and re-setting them)
    TfHashMap<SdfPath, Connections, SdfPath::Hash> connections;
    for (const HdMaterialRelationship& rel : network.relationships) {
        Connections& conn = connections[rel.outputId.MakeAbsolutePath(id)];
        conn[rel.outputName.GetString()] = rel.inputId.MakeAbsolutePath(id);
    }

    MoonrayObject last;
    for (const HdMaterialNode& node : network.nodes) {
        MoonrayObject next;

        // Moonray name must be absolute so that it is unique in the scene.
        // (HDM-401 : USD 0.25.5 returns relative node paths)
        SdfPath absPath = node.path.MakeAbsolutePath(id);
        next = makeMoonrayShader(renderDelegate,
                                 sceneDelegate,
                                 node,
                                 connections[absPath],
                                 id,
                                 absPath);
        if (next.isValid()) last = next; // HDM-368 : don't give up on error
    }

    return last.isValid() ? last : MoonrayObject();
}

MoonrayObject
getTerminal(const SdfPath& id,
            const std::string& terminalName,
            HdMoonray_RenderDelegate& renderDelegate,
            HdSceneDelegate* sceneDelegate)
{
    MoonrayObject terminal = getTerminalInternal(id, terminalName, renderDelegate, sceneDelegate);
#if defined(USE_PROXY_TERMINAL)
    // where possible, we return a "proxy" object that has the same effect as the actual terminal,
    // but is named independently of the material network content. Assignments of the proxy will remain valid
    // even if the material network is modified in a way that changes the rdl2 name of the terminal.
    if (terminal.isValid() && terminal.hasInterfaceType(MoonrayAttribute::InterfaceType::INTERFACE_MATERIAL)) {
        MoonrayObject proxy = renderDelegate.scene().createObject(rdlClassSwitchMaterial, id, "_" + terminalName);
        if (proxy.isValid()) {
            UpdateGuard guard(proxy);
            proxy.set(rdlAttrSwitchChoice, 0);
            proxy.set(rdlAttrSwitchMaterial0, terminal);
            return proxy;
        }
    }
#endif
    return terminal;
}

MoonrayObject
getNodeByConnection(const SdfPath& id, 
                    const std::string& paramName,
                    HdMoonray_RenderDelegate& renderDelegate, 
                    HdSceneDelegate* sceneDelegate)
{
    MoonrayObject ret = MoonrayObject();
    VtValue hdMatVal = sceneDelegate->GetMaterialResource(id);
    if (!hdMatVal.IsHolding<HdMaterialNetworkMap>()) {
        return ret;
    }
    const HdMaterialNetworkMap& networkmap = hdMatVal.UncheckedGet<HdMaterialNetworkMap>();
    SdfPath inputId;
    for (auto const& iter : networkmap.map) {
        const HdMaterialNetwork & network = iter.second;
        for (const HdMaterialRelationship& rel : network.relationships) {
            if (rel.outputName == paramName){
                inputId = rel.inputId;
                break;
            }
        }
        if (inputId.IsEmpty())
            continue;

        // found the connected network, import all the shader nodes
        // and set the connected one
        Connections connections;
        for (const HdMaterialNode & node : network.nodes) {
            // we have to skip the actual light filter node
            if (node.identifier == "MoonrayLightFilter" || 
                node.path == id) {
                continue;
            }
            const std::string nodeName = node.path.GetString();
            MoonrayObject shader = makeMoonrayShader(renderDelegate, 
                                                     sceneDelegate, 
                                                     node, 
                                                     connections,
                                                     id,
                                                     node.path.MakeAbsolutePath(id));
            if (shader.isNull()) continue;
            if (node.path == inputId) ret = shader;
        }
    }
    return ret;
}

void
dumpMaterialNetworkMap(const HdMaterialNetworkMap& networkmap)
{
    std::cout << "=== Material Networks ===" << std::endl;
    for (auto const& iter : networkmap.map) {
        const TfToken & terminalName = iter.first;
        const HdMaterialNetwork & network = iter.second;

        std::cout << "Terminal '" << terminalName << "':" << std::endl;

        std::cout << "  primvars:";
        for (const TfToken& primvarName : network.primvars) {
            std::cout << " " << primvarName;
        }
        std::cout << std::endl;

        unsigned i = 0;
        for (const HdMaterialNode & node : network.nodes) {
            std::cout << "  node " << i++ << ": " << node.identifier << " " << node.path << std::endl;
            for (auto const& jter : node.parameters) {
                std::cout << "    " << jter.first << " = " << jter.second
                          << " [" << jter.second.GetTypeName() << "] " << std::endl;
            }
        }

        for (const HdMaterialRelationship& rel : network.relationships) {
            std::cout << "  " << rel.outputId << "." << rel.outputName
                      << " bound to "<< rel.inputId << "." << rel.inputName
                      <<  std::endl;
        }
        std::cout << "---" << std::endl;
    }

    std::cout << "=========================" << std::endl;
}


} // namespace hdMoonray
