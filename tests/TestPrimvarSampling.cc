// SPDX-License-Identifier: Apache-2.0

#include <hydramoonray/geometryBase.h>
#include <hydramoonray/mesh.h>
#include <hydramoonray/NullRenderer.h>
#include <hydramoonray/renderDelegate.h>
#include <pxr/imaging/hd/renderIndex.h>
#include <pxr/imaging/hd/sceneDelegate.h>
#include <scene_rdl2/scene/rdl2/Geometry.h>
#include <scene_rdl2/scene/rdl2/Layer.h>
#include <scene_rdl2/scene/rdl2/Light.h>
#include <scene_rdl2/scene/rdl2/LightSet.h>
#include <scene_rdl2/scene/rdl2/UserData.h>
#include <iostream>
#include <map>
#include <memory>
#include <stdexcept>

using namespace pxr;
using namespace hdMoonray;

namespace {
class Samples final : public HdSceneDelegate {
public:
    explicit Samples(HdRenderIndex* index) : HdSceneDelegate(index, SdfPath("/samples")) {}
    struct Primvar {
        VtValue value;
        HdInterpolation interpolation;
        TfToken role;
    };
    VtVec3fArray first, second;
    std::map<TfToken, Primvar> primvars;
    VtArray<TfToken> GetCategories(const SdfPath&) override { return {}; }
    HdPrimvarDescriptorVector GetPrimvarDescriptors(const SdfPath&, HdInterpolation interp) override
    {
        HdPrimvarDescriptorVector descriptors;
        for (const auto& entry : primvars) {
            if (entry.second.interpolation == interp) {
                descriptors.emplace_back(entry.first, interp, entry.second.role);
            }
        }
        return descriptors;
    }
    VtValue Get(const SdfPath& path, const TfToken& key) override
    {
        const auto found = primvars.find(key);
        return found == primvars.end() ? HdSceneDelegate::Get(path, key) : found->second.value;
    }
    size_t SamplePrimvar(const SdfPath&, const TfToken&, float start, float end,
                         size_t capacity, float* times, VtValue* values) override
    {
        if (capacity >= 2) {
            times[0] = start; times[1] = end;
            values[0] = VtValue(first); values[1] = VtValue(second);
        }
        return 2;
    }
};

class Probe final : public HdMoonray_GeometryBase {
public:
    Probe(HdRprim* prim, rdl2::SceneObject* object)
        : HdMoonray_GeometryBase(prim) { mGeometry = MoonrayObject(object); }
    void sample(Samples& samples, HdMoonray_RenderDelegate& delegate)
    {
        UpdateGuard guard(delegate, mGeometry);
        // Use the production points dispatch and a mesh proxy's actual attributes.
        primvarChanged(&samples, delegate, HdTokens->points, VtValue(samples.second),
                       HdInterpolationVertex, TfToken());
    }
    rdl2::SceneObject* sync(Samples& samples, HdMoonray_RenderDelegate& delegate, HdDirtyBits bits)
    {
        syncAll("RdlMeshGeometry", &samples, delegate, &bits, TfToken());
        return mGeometry.sceneObject();
    }
    using HdMoonray_GeometryBase::resetGeometryObject;
};

void check(rdl2::SceneObject* object, const char* name, const VtVec3fArray& expected)
{
    const auto& actual = object->get<rdl2::Vec3fVector>(name);
    if (actual.size() != expected.size()) throw std::runtime_error("sample array size mismatch");
    for (size_t i = 0; i < actual.size(); ++i) {
        for (int c = 0; c < 3; ++c) {
            if (actual[i][c] != expected[i][c]) throw std::runtime_error("stale sample vertex");
        }
    }
}

const rdl2::UserData* findUserData(const rdl2::SceneObject& object, const std::string& name)
{
    const rdl2::UserData* match = nullptr;
    for (const auto* attr : object.get<rdl2::SceneObjectVector>("primitive_attributes")) {
        const auto* data = attr->asA<rdl2::UserData>();
        if (data && (data->getVec3fKey() == name || data->getColorKey() == name)) {
            if (match) throw std::runtime_error("duplicate user data for " + name);
            match = data;
        }
    }
    return match;
}

void checkPosition(const rdl2::SceneObject& object, const std::string& name,
                   const rdl2::Vec3f& expected, rdl2::UserData::Rate rate)
{
    const auto* data = findUserData(object, name);
    if (!data || !data->hasVec3fData() || data->hasColorData() ||
        data->getVec3fValues() != rdl2::Vec3fVector{expected} || data->getRate() != rate) {
        throw std::runtime_error("wrong position user data for " + name);
    }
}

void checkRestAlias(Samples& samples, HdMoonray_RenderDelegate& delegate)
{
    HdMoonray_Mesh mesh(SdfPath("/samples/referenceMesh"));
    Probe probe(&mesh, nullptr);
    const TfToken rest("rest"), refP("ref_P");
    const GfVec3f restPoint(1, 2, 3), editedRest(2, 3, 5), refPoint(7, 11, 13);
    auto sync = [&]() -> const rdl2::SceneObject& {
        return *probe.sync(samples, delegate, HdChangeTracker::DirtyPrimvar);
    };

    if (findUserData(sync(), "ref_P")) throw std::runtime_error("created ref_P without rest");
    samples.primvars[rest] = {VtValue(VtVec3fArray{restPoint}), HdInterpolationVertex,
                              HdPrimvarRoleTokens->point};
    const auto& withRest = sync();
    checkPosition(withRest, "rest", {1, 2, 3}, rdl2::UserData::VERTEX);
    checkPosition(withRest, "ref_P", {1, 2, 3}, rdl2::UserData::VERTEX);

    samples.primvars[refP] = {VtValue(VtVec3fArray{refPoint}), HdInterpolationUniform,
                              HdPrimvarRoleTokens->point};
    checkPosition(sync(), "ref_P", {7, 11, 13}, rdl2::UserData::UNIFORM);
    samples.primvars[rest] = {VtValue(VtVec3fArray{editedRest}), HdInterpolationVertex,
                              HdPrimvarRoleTokens->color};
    const auto& edited = sync();
    checkPosition(edited, "ref_P", {7, 11, 13}, rdl2::UserData::UNIFORM);
    const auto* restData = findUserData(edited, "rest");
    if (!restData || !restData->hasColorData()) throw std::runtime_error("rest lost its authored role");

    samples.primvars[refP].value = VtValue();
    checkPosition(sync(), "ref_P", {2, 3, 5}, rdl2::UserData::VERTEX);
    samples.primvars[refP].value = VtValue(VtVec3fArray{GfVec3f(17, 19, 23)});
    checkPosition(sync(), "ref_P", {17, 19, 23}, rdl2::UserData::UNIFORM);
    samples.primvars.erase(refP);
    checkPosition(*probe.sync(samples, delegate, HdChangeTracker::Clean),
                  "ref_P", {2, 3, 5}, rdl2::UserData::VERTEX);

    probe.resetGeometryObject(delegate);
    checkPosition(*probe.sync(samples, delegate, HdChangeTracker::Clean),
                  "ref_P", {2, 3, 5}, rdl2::UserData::VERTEX);

    samples.primvars[rest].value = VtValue(VtVec3fArray());
    if (findUserData(sync(), "ref_P")) throw std::runtime_error("empty rest left ref_P attached");
    samples.primvars[rest].value = VtValue(VtVec3fArray{editedRest});
    checkPosition(sync(), "ref_P", {2, 3, 5}, rdl2::UserData::VERTEX);

    samples.primvars.erase(rest);
    const auto& removed = sync();
    if (findUserData(removed, "rest") || findUserData(removed, "ref_P")) {
        throw std::runtime_error("rest removal left user data attached");
    }
    probe.resetGeometryObject(delegate);
}
}

int main()
{
    try {
        HdMoonray_RenderDelegate delegate(new NullRenderer);
        delegate.scene().enableTimeSamplingInterval(true);
        std::unique_ptr<HdRenderIndex> index(HdRenderIndex::New(&delegate, {}));
        Samples samples(index.get());
        checkRestAlias(samples, delegate);
        HdMoonray_Mesh mesh(SdfPath("/samples/mesh"));
        auto* object = delegate.acquireSceneContext().createSceneObject("RdlMeshGeometry", "/samples/data");
        Probe probe(&mesh, object);
        // Returning to an earlier frame must replace every vertex in both arrays.
        for (const float frame : {1.0f, 10.0f, 1.0f}) {
            samples.first = {GfVec3f(frame-1, 0, 0), GfVec3f(0, frame-1, 0), GfVec3f(0, 0, frame-1)};
            samples.second = {GfVec3f(frame, 0, 0), GfVec3f(0, frame, 0), GfVec3f(0, 0, frame)};
            probe.sample(samples, delegate);
            check(object, "vertex_list_0", samples.first);
            check(object, "vertex_list_1", samples.second);
        }
        samples.first.clear(); samples.second.clear();
        probe.sample(samples, delegate);
        check(object, "vertex_list_0", samples.first);
        check(object, "vertex_list_1", samples.second);

        // Native scene-index rig replacement can sync only lights, not mesh
        // categories. Refresh the existing layer assignment in that case.
        auto& scene = delegate.scene();
        auto firstLight = scene.createObject("RectLight", SdfPath("/lights/first"));
        auto secondLight = scene.createObject("RectLight", SdfPath("/lights/second"));
        scene.addLight(); // prevent the default dome from entering these sets
        scene.setCategory(firstLight, LightCategory, TfToken());
        if (!scene.consumeAssignmentChanges()) throw std::runtime_error("new light membership not recorded");
        if (scene.consumeAssignmentChanges()) throw std::runtime_error("unchanged categories stayed dirty");
        const auto* layer = scene.sceneContext().getSceneObject("/DEFAULT/defaultLayer")->asA<rdl2::Layer>();
        for (const MoonrayObject light : {firstLight, secondLight, firstLight}) {
            scene.releaseCategory(firstLight, LightCategory, TfToken());
            scene.releaseCategory(secondLight, LightCategory, TfToken());
            scene.setCategory(light, LightCategory, TfToken());
            probe.refreshAssignments(&samples, delegate);
            const auto assignment = layer->begin(object->asA<rdl2::Geometry>());
            if (assignment == layer->end(object->asA<rdl2::Geometry>())) {
                throw std::runtime_error("missing refreshed geometry assignment");
            }
            const auto* lights = layer->lookupLightSet(*assignment);
            if (!lights || lights->getLights().size() != 1 ||
                !lights->contains(light.sceneObjectAs<rdl2::Light>())) {
                throw std::runtime_error("stale rig light assignment");
            }
            scene.consumeAssignmentChanges();
            scene.setCategory(light, LightCategory, TfToken());
            if (scene.consumeAssignmentChanges()) throw std::runtime_error("duplicate light membership caused update");
        }
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
    return 0;
}
