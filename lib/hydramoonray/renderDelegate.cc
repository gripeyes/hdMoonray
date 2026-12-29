// Copyright 2023-2024 DreamWorks Animation LLC
// SPDX-License-Identifier: Apache-2.0

#include "renderDelegate.h"
#include "basisCurves.h"
#include "camera.h"
#include "instancer.h"
#include "light.h"
#include "MoonrayLightFilter.h"
#include "material.h"
#include "mesh.h"
#include "MurmurHash3.h"
#include "points.h"
#include "procedural.h"
#include "renderBuffer.h"
#include "renderVar.h"
#include "Renderer.h"
#include "renderPass.h"
#include "renderSettingsPrim.h"
#include "volume.h"
#include "tokens.h"

#include <pxr/imaging/hd/extComputation.h>
#include <pxr/base/gf/vec2f.h>

#include <iostream>
#include <cstdio>
#include <cstdlib>
#include <cstring>

using namespace pxr;

namespace hdMoonray {

static const TfToken renderingColorSpaceToken("renderingColorSpace");
static const TfToken stageMetersPerUnitToken("stageMetersPerUnit");
static const TfToken sceneScaleTokens[] = {
    TfToken("sceneVariable:scene_scale"), TfToken("sceneVariable_scene_scale")
};


HdMoonray_RenderDelegate::HdMoonray_RenderDelegate(Renderer* renderer)
    : HdRenderDelegate(),
      mScene(*this, renderer),
      mOptions(*this),
      mRenderSettings(*this)
{
    _constructor();
}

HdMoonray_RenderDelegate::HdMoonray_RenderDelegate(Renderer* renderer, HdRenderSettingsMap const& settings)
    : HdRenderDelegate(settings),
      mScene(*this, renderer),
      mOptions(*this),
      mRenderSettings(*this)
{
    _constructor();
}

void
HdMoonray_RenderDelegate::_constructor()
{
    // Both disk and MPlay husk renders identify their stage at delegate creation.
    mIsHusk = !GetRenderSetting(TfToken("usdFilename")).IsEmpty();

    mRenderSettings.addDescriptors(mRenderSettingDescriptors);
    mScene.renderer()->addDescriptors(mRenderSettingDescriptors);
    _PopulateDefaultSettings(mRenderSettingDescriptors);
    renderParam.This = this;

    // HdRenderDelegate(settings) stores constructor settings without calling
    // our SetRenderSetting override.  Apply the standard working-space setting
    // before the scene initializes so texture DSOs see the correct bridge value
    // on their first load.
    const VtValue initialColorSpace = GetRenderSetting(renderingColorSpaceToken);
    if (!initialColorSpace.IsEmpty()) {
        TfToken colorSpace;
        if (initialColorSpace.IsHolding<TfToken>()) {
            colorSpace = initialColorSpace.UncheckedGet<TfToken>();
        } else if (initialColorSpace.IsHolding<std::string>()) {
            colorSpace = TfToken(initialColorSpace.UncheckedGet<std::string>());
        }
        if (mColorManagement.setRenderingColorSpace(colorSpace)) {
            const std::string message =
                "hdMoonray OCIO initial renderingColorSpace: " +
                mColorManagement.diagnosticSummary();
            if (mColorManagement.diagnosticNeedsWarning()) Logger::warn(message);
            else Logger::info(message);
        }
    }
    mScene.initialize();
}

HdMoonray_RenderDelegate::~HdMoonray_RenderDelegate()
{
}

void
HdMoonray_RenderDelegate::CommitResources(HdChangeTracker *tracker) 
{}

HdCommandDescriptors HdMoonray_RenderDelegate::GetCommandDescriptors() const
{
    HdCommandDescriptors descriptors;
    descriptors.emplace_back(HdMoonrayTokens->reload_textures, "Reload textures");
    descriptors.emplace_back(HdMoonrayTokens->restart_arras, "Restart Arras");
    descriptors.emplace_back(HdMoonrayTokens->output_rdl, "Output Rdl");
    return descriptors;
}

bool HdMoonray_RenderDelegate::InvokeCommand(const TfToken& command, const HdCommandArgs& args)
{
    if (command == HdMoonrayTokens->reload_textures) {
        mScene.renderer()->invalidateAllTextureResources();
        return true;
    } else if (command == HdMoonrayTokens->restart_arras) {
        mScene.renderer()->restartRenderer();
        return true;
    } else if (command == HdMoonrayTokens->output_rdl) {
        mScene.renderer()->outputRdl(options().getRdlOutput());
        return true;
    }
    return false;
}

// This token is repeated from usdVolImaging which we cannot access from here.
static TfToken openvdbAssetToken("openvdbAsset");

TfTokenVector const&
HdMoonray_RenderDelegate::GetSupportedRprimTypes() const
{
    static const TfTokenVector SUPPORTED_RPRIM_TYPES = {
        HdPrimTypeTokens->mesh,
        HdPrimTypeTokens->basisCurves,
        HdPrimTypeTokens->points,
        HdPrimTypeTokens->volume,
        HdMoonrayTokens->procedural
    };
    return SUPPORTED_RPRIM_TYPES;
}


TfTokenVector const&
HdMoonray_RenderDelegate::GetSupportedSprimTypes() const
{
    static const TfTokenVector SUPPORTED_SPRIM_TYPES = {
        HdPrimTypeTokens->camera,
        HdPrimTypeTokens->material,
        HdPrimTypeTokens->cylinderLight,
        HdPrimTypeTokens->diskLight,
        HdPrimTypeTokens->distantLight,
        HdPrimTypeTokens->domeLight,
        HdPrimTypeTokens->rectLight,
        HdPrimTypeTokens->sphereLight,
        HdMoonrayTokens->geometryLight,
        HdPrimTypeTokens->lightFilter,
        HdPrimTypeTokens->extComputation,
    };
    return SUPPORTED_SPRIM_TYPES;
}

TfTokenVector const&
HdMoonray_RenderDelegate::GetSupportedBprimTypes() const
{
    static const TfTokenVector SUPPORTED_BPRIM_TYPES = {
        HdPrimTypeTokens->renderBuffer,
        HdPrimTypeTokens->renderSettings,
        openvdbAssetToken,
    };
    return SUPPORTED_BPRIM_TYPES;
}

HdResourceRegistrySharedPtr
HdMoonray_RenderDelegate::GetResourceRegistry() const
{
    static HdResourceRegistrySharedPtr ptr;
    if (not ptr) ptr.reset(new HdResourceRegistry());
    return ptr;
}

// Result of this is passed to RenderBuffer::Allocate
HdAovDescriptor
HdMoonray_RenderDelegate::GetDefaultAovDescriptor(TfToken const& name) const
{
    return HdMoonray_RenderVar::getAovDescriptor(name);
}

VtDictionary
HdMoonray_RenderDelegate::GetRenderStats() const
{
    VtDictionary stats;
    if (hasMissingOfflineCamera()) {
        stats["huskErrorStatus"] = 1;
    } else if (mScene.renderer() && mScene.renderer()->isFrameComplete() && mScene.renderer()->hasFailed()) {
        // Houdini uses this integer to set the husk process exit status.
        static const TfToken huskErrorStatus("huskErrorStatus");
        static const TfToken rpAnn("renderProgressAnnotation");
        stats[huskErrorStatus] = 1;
        stats[rpAnn] = mScene.renderer()->getStatusString();
    } else if (mScene.renderer() && !mScene.renderer()->isFrameComplete()) {
        auto progress = mScene.renderer()->getProgress();
        // This is the only value usdview reads, you have to turn on "View/Heads-Up Display/GPU Stats" to see it
        stats[HdPerfTokens->numCompletedSamples] = int(progress * 100000);
        // Values used by Houdini:
        // See $HFS/toolkit/include/HUSD/XUSD_Tokens.h for full list
        static const TfToken percentDone("percentDone");
        stats[percentDone] = progress * 100;
        static const TfToken totalClockTime("totalClockTime");
        stats[totalClockTime] = mScene.renderer()->getElapsedSeconds();
        static const TfToken rpAnn("renderProgressAnnotation");
        const std::string status = mScene.renderer()->getStatusString();
        if (!status.empty()) {
            stats[rpAnn] = status;
        }
    } else {
        addCryptomatteStats(stats);
    }
    return stats;
}

void
HdMoonray_RenderDelegate::addCryptomatteName(const std::string& name, float id)
{
    std::lock_guard<std::mutex> lock(mCryptomatteMutex);
    mCryptomatteNames[name] = id;
}

// husk writes these into the image, where compositors look for them
void
HdMoonray_RenderDelegate::addCryptomatteStats(VtDictionary& stats) const
{
    if (!mCryptomatte) return;
    const auto hex = [](float id) {
        uint32_t bits;
        std::memcpy(&bits, &id, sizeof(bits));
        char text[9];
        std::snprintf(text, sizeof(text), "%08x", bits);
        return std::string(text);
    };
    std::string manifest; // JSON. Prim and part names have nothing to escape
    {
        std::lock_guard<std::mutex> lock(mCryptomatteMutex);
        for (const auto& [name, id] : mCryptomatteNames) {
            manifest += (manifest.empty() ? "{\"" : ",\"") + name + "\":\"" + hex(id) + "\"";
        }
    }
    manifest += manifest.empty() ? "{}" : "}";
    const std::string layer = HdMoonrayTokens->cryptomatte.GetString();
    const std::string key = "cryptomatte/" + hex(MurmurHash3_to_float(layer.c_str())).substr(0, 7) + "/";
    stats[key + "name"] = layer;
    stats[key + "hash"] = std::string("MurmurHash3_32");
    stats[key + "conversion"] = std::string("uint32_to_float32");
    stats[key + "manifest"] = manifest;
}

bool
HdMoonray_RenderDelegate::IsPauseSupported() const
{
    return true;
}

bool
HdMoonray_RenderDelegate::Pause()
{
    if (mScene.renderer()) mScene.renderer()->pause();
    return true;
}

bool
HdMoonray_RenderDelegate::Resume()
{
    if (mScene.renderer()) mScene.renderer()->resume();
    return true;
}

HdRenderPassSharedPtr
HdMoonray_RenderDelegate::CreateRenderPass(HdRenderIndex *renderIndex,
                                 HdRprimCollection const& collection)
{
    mRenderIndex = renderIndex;
    return HdRenderPassSharedPtr(new HdMoonray_RenderPass(renderIndex, collection, this));
}

HdInstancer*
HdMoonray_RenderDelegate::CreateInstancer(HdSceneDelegate *sceneDelegate,
                                SdfPath const& id)
{
    return new HdMoonray_Instancer(sceneDelegate, id);
}

void
HdMoonray_RenderDelegate::DestroyInstancer(HdInstancer *instancer)
{
    delete instancer;
}

HdRprim*
HdMoonray_RenderDelegate::CreateRprim(TfToken const& typeId,
                            SdfPath const& rprimId)
{
    if (typeId == HdPrimTypeTokens->mesh) {
        return new HdMoonray_Mesh(rprimId);
    } else if (typeId == HdPrimTypeTokens->basisCurves) {
        return new HdMoonray_BasisCurves(rprimId);
    } else  if (typeId == HdPrimTypeTokens->points) {
        return new HdMoonray_Points(rprimId);
    } else  if (typeId == HdPrimTypeTokens->volume) {
        auto p = new HdMoonray_Volume(rprimId);
        if (not rprimId.IsEmpty())
            mVolumes.insert(p);
        return p;
    } else  if (typeId == HdMoonrayTokens->procedural) {
        auto p = new HdMoonray_Procedural(rprimId);
        if (not rprimId.IsEmpty())
            mProcedurals.insert(p);
        return p;
    } else {
        Logger::warn(rprimId, ": unknown Rprim type ", typeId);
        return nullptr;
    }
}

void
HdMoonray_RenderDelegate::DestroyRprim(HdRprim *rPrim)
{
    mProcedurals.erase(rPrim);
    mVolumes.erase(rPrim);

    delete rPrim;
}

HdSprim*
HdMoonray_RenderDelegate::CreateSprim(TfToken const& typeId,
                            SdfPath const& sprimId)
{
    if (typeId == HdPrimTypeTokens->camera) {
        return new HdMoonray_Camera(sprimId);
    } else  if (typeId == HdPrimTypeTokens->material) {
        return new HdMoonray_Material(sprimId);
    } else if (typeId == HdPrimTypeTokens->extComputation) {
        return new HdExtComputation(sprimId); // no subclass needed
    } else if (typeId == HdPrimTypeTokens->lightFilter) {
        return new MoonrayLightFilter(typeId, sprimId);
    } else if (typeId == HdMoonrayTokens->geometryLight) {
        auto p = new HdMoonray_Light(typeId, sprimId);
        if (not sprimId.IsEmpty())
            mLights.insert(p);
        return p;
    }
    else if (HdMoonray_Light::isSupportedType(typeId)) {
        auto p = new HdMoonray_Light(typeId, sprimId);
        if (not sprimId.IsEmpty())
            mLights.insert(p);
        return p;
    }
    Logger::warn(sprimId, ": unknown Sprim type ", typeId);
    return nullptr;
}

HdSprim *
HdMoonray_RenderDelegate::CreateFallbackSprim(TfToken const& typeId)
{
    // all other sprims set the default values in the constructor
    return CreateSprim(typeId, SdfPath::EmptyPath());
}

void
HdMoonray_RenderDelegate::DestroySprim(HdSprim *sPrim)
{
    mLights.erase(sPrim);
    // The geometry is not synced when its material is removed
    auto material = dynamic_cast<HdMoonray_Material*>(sPrim);
    if (material && material->assigned()) mScene.setAssignmentsChanged();
    delete sPrim;
}

HdBprim *
HdMoonray_RenderDelegate::CreateBprim(TfToken const& typeId,
                            SdfPath const& bprimId)
{
    if (typeId == HdPrimTypeTokens->renderBuffer) {
        return new HdMoonray_RenderBuffer(bprimId);
    } else if (typeId == HdPrimTypeTokens->renderSettings) {
        return new HdMoonray_RenderSettings(bprimId);
    } else if (typeId == openvdbAssetToken) {
        return new HdMoonray_OpenVdbAsset(bprimId);
    } else {
        Logger::warn(bprimId, ": unknown Bprim type ", typeId);
        return nullptr;
    }
}

HdBprim *
HdMoonray_RenderDelegate::CreateFallbackBprim(TfToken const& typeId)
{
    // all bprims set the default values in the constructor
    return CreateBprim(typeId, SdfPath::EmptyPath());
}

void
HdMoonray_RenderDelegate::DestroyBprim(HdBprim *bPrim)
{
    delete bPrim;
}

void 
HdMoonray_RenderDelegate::SetRenderSetting(TfToken const& key, VtValue const& value)
{
    // allow moonray: prefixed settings, since this may appear in a RenderSettings prim
    const std::string strippedKey = SdfPath::StripPrefixNamespace(key.GetString(),"moonray").first;
    HdRenderDelegate::SetRenderSetting(TfToken(strippedKey), value);

    if (strippedKey == renderingColorSpaceToken.GetString()) {
        TfToken colorSpace;
        if (value.IsHolding<TfToken>()) colorSpace = value.UncheckedGet<TfToken>();
        else if (value.IsHolding<std::string>()) colorSpace = TfToken(value.UncheckedGet<std::string>());
        setRenderingColorSpace(colorSpace);
    }

    if (options().getShowRenderSettingChanges()) {
        std::cout << "Render setting changed: " << strippedKey << " = " << value << std::endl;
    }
}

void
HdMoonray_RenderDelegate::setRenderingColorSpace(const TfToken& token)
{
    if (mColorManagement.setRenderingColorSpace(token)) colorConfigChanged();
}

void
HdMoonray_RenderDelegate::colorConfigChanged()
{

    const std::string message =
        "hdMoonray OCIO renderingColorSpace changed: " +
        mColorManagement.diagnosticSummary();
    if (mColorManagement.diagnosticNeedsWarning()) Logger::warn(message);
    else Logger::info(message);

    markColorDependentSprimsDirty();
    markAllRprimsDirty(HdChangeTracker::DirtyMaterialId | HdChangeTracker::DirtyPrimvar);
    if (mScene.renderer()) {
        mScene.renderer()->invalidateAllTextureResources();
        mScene.renderer()->restartRenderer();
    }
}

void
HdMoonray_RenderDelegate::markColorDependentSprimsDirty()
{
    // In Houdini's native Hydra 2 scene-index mode the legacy change tracker
    // is read-only. Houdini recreates this delegate for renderingColorSpace
    // because the setting is listed in restartrendersettings; explicit dirty
    // propagation remains necessary for legacy/emulation clients.
    if (!mRenderIndex || !mRenderIndex->GetEmulationSceneIndex()) return;
    HdChangeTracker& tracker = mRenderIndex->GetChangeTracker();
    for (const TfToken& type : {HdPrimTypeTokens->material, HdPrimTypeTokens->lightFilter}) {
        for (const SdfPath& id : mRenderIndex->GetSprimSubtree(type, SdfPath::AbsoluteRootPath())) {
            tracker.MarkSprimDirty(id, HdChangeTracker::AllDirty);
        }
    }
    markAllLightsDirty(HdChangeTracker::AllDirty);
}

////////////////////////////////////////////////////////////////////////////////

void
HdMoonray_RenderDelegate::applySettings()
{
    // A native scene index owns prim invalidation. An environment-only change
    // must wait for a fresh delegate there, or a reconnect would send previously
    // converted attributes alongside textures using the new configuration.
    if (mColorManagement.refreshConfig(!mRenderIndex || mRenderIndex->GetEmulationSceneIndex())) {
        colorConfigChanged();
    }
    unsigned v = GetRenderSettingsVersion();
    if (v != mPreviousRenderSettings) {
        mPreviousRenderSettings = v;
        mRenderSettings.apply(); 
        if (options().getShowAllRenderSettings()) {
            showAllRenderSettings();
            options().setShowAllRenderSettings(false);
        }
        mScene.renderer()->applySettings(mRenderSettings);
        mScene.renderer()->setIsHoudini(options().isHoudini());
    }
}

void
HdMoonray_RenderDelegate::resetSettingsToDefaults()
{
    const VtValue stageScale = GetRenderSetting(stageMetersPerUnitToken);
    _settingsMap.clear();
    mBufferedSceneScaleSettings.clear();
    _PopulateDefaultSettings(mRenderSettingDescriptors);
    if (!stageScale.IsEmpty()) {
        _settingsMap[stageMetersPerUnitToken] = stageScale;
    }
    _settingsVersion++; // force update on next applySettings() call
    if (options().getShowRenderSettingChanges()) {
        std::cout << "Render settings reset to defaults" << std::endl;
    }
}

void
HdMoonray_RenderDelegate::setRenderSettings(VtDictionary const& namespacedSettings)
{
    // namespacedSettings comes from a RenderSettingsBase prim.
    // we could choose to only apply settings in the "moonray:" namespace, but it's unclear
    // whether this standard is followed everywhere.
    for (const auto& entry : namespacedSettings) {
        SetRenderSetting(TfToken(entry.first), entry.second);
    }
}

bool
HdMoonray_RenderDelegate::setBufferedRenderSettings(const VtDictionary* namespacedSettings)
{
    const unsigned previousVersion = GetRenderSettingsVersion();
    HdRenderSettingsMap scaleSettings;
    if (namespacedSettings) {
        for (const auto& entry : *namespacedSettings) {
            const TfToken key(SdfPath::StripPrefixNamespace(entry.first, "moonray").first);
            if (key == sceneScaleTokens[0] || key == sceneScaleTokens[1]) {
                if (!entry.second.IsEmpty()) {
                    scaleSettings[key] = entry.second;
                }
            } else {
                SetRenderSetting(TfToken(entry.first), entry.second);
            }
        }
    }

    // Keep the active prim's scale separate from settings supplied by the
    // client so removing the prim opinion reveals the client's current value.
    if (mBufferedSceneScaleSettings != scaleSettings) {
        mBufferedSceneScaleSettings.swap(scaleSettings);
        ++_settingsVersion;
    }
    return GetRenderSettingsVersion() != previousVersion;
}

VtValue
HdMoonray_RenderDelegate::sceneScaleSetting() const
{
    for (const TfToken& key : sceneScaleTokens) {
        const auto it = mBufferedSceneScaleSettings.find(key);
        if (it != mBufferedSceneScaleSettings.end()) {
            return it->second;
        }
        const VtValue setting = GetRenderSetting(key);
        if (!setting.IsEmpty()) {
            return setting;
        }
    }
    return GetRenderSetting(stageMetersPerUnitToken);
}

void
HdMoonray_RenderDelegate::showAllRenderSettings()
{
    std::cout << "---------------------------------" << std::endl;
    std::cout << "Render Settings:" << std::endl;
    for (const auto& entry : _settingsMap) {
        std::cout << "  " << entry.first << ": " << entry.second.GetTypeName() << " = " << entry.second << std::endl;
    }
    std::cout << "---------------------------------" << std::endl;
}


static bool
contains(const TfTokenVector& tags, const TfToken& tag)
{
    return std::find(tags.begin(), tags.end(), tag) != tags.end();
}

bool
HdMoonray_RenderDelegate::setRenderTags(HdRenderIndex* index, const TfTokenVector& tags)
{
    if (tags == mRenderTags) return false;
    // fix Pixar bug https://github.com/PixarAnimationStudios/USD/issues/801
    // by turning off any rprims with a removed purpose
    TfTokenVector removed;
    for (auto& t : mRenderTags)
        if (not contains(tags, t)) removed.push_back(t);
    mRenderTags = tags;
    if (not removed.empty()) {
        for (auto& id : index->GetRprimIds()) {
            if (contains(removed, index->GetRenderTag(id)))
                (const_cast<HdRprim*>(index->GetRprim(id)))->Finalize(&renderParam);
        }
    }
    return true;
}


// Without scene index emulation the change tracker rejects these calls. Houdini restarts
// the renderer instead, for the settings listed in UsdRenderers.json
void HdMoonray_RenderDelegate::markAllLightsDirty(HdDirtyBits bits)
{
    if (!mRenderIndex || !mRenderIndex->GetEmulationSceneIndex()) return;
    for (auto& p : mLights)
        mRenderIndex->GetChangeTracker().MarkSprimDirty(p->GetId(), bits);
}

void HdMoonray_RenderDelegate::markAllProceduralsDirty(HdDirtyBits bits)
{
    if (!mRenderIndex || !mRenderIndex->GetEmulationSceneIndex()) return;
    for (auto& p : mProcedurals)
        mRenderIndex->GetChangeTracker().MarkRprimDirty(p->GetId(), bits);
}

void HdMoonray_RenderDelegate::markAllVolumesDirty(HdDirtyBits bits)
{
    if (!mRenderIndex || !mRenderIndex->GetEmulationSceneIndex()) return;
    for (auto& p : mVolumes)
        mRenderIndex->GetChangeTracker().MarkRprimDirty(p->GetId(), bits);
}

void HdMoonray_RenderDelegate::markAllRprimsDirty(HdDirtyBits bits)
{
    if (!mRenderIndex || !mRenderIndex->GetEmulationSceneIndex()) return;
    HdChangeTracker& tracker = mRenderIndex->GetChangeTracker();
    for (const SdfPath& id : mRenderIndex->GetRprimIds())
        tracker.MarkRprimDirty(id, bits);
}

}
