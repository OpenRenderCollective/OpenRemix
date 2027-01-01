#pragma once
#include "scene/resources.h"
#include "usd/loader.h"
#include <unordered_set>
#include <chrono>
#include <future>
#include <map>
#include <mutex>
#include <remix/remix_native_ext.h>
#include <set>
#include <unordered_map>

namespace remix::usd {
  // CPU resources only. Draws hold shared ownership while GPU retirement proceeds.
  // A mod's mesh made ready off the Present thread (a mod's load): surfaces with
  // their corners welded, and all but their materials' handles set.
  struct PreparedMesh {
    std::string id;
    remixapi_Transform transform{};
    bool doubleSided = false;
    std::shared_ptr<const Json> alphaState; // shared by the copies of an instancer, and as read from the cache
    uint32_t bones = 0; // the most a surface's joints name
    float drawDistance = 0; // ComposedMesh::drawDistance
    // One draw per run of surfaces with the same category flags.
    struct Part {
      uint32_t flags = 0;
      uint64_t key = 0; // of PreparedMeshes::parts; the same in a mod: the same geometry
    };
    std::vector<Part> parts;
  };
  // A mod's load: what was made ready, shared between its meshes.
  struct PreparedMeshes {
    std::vector<PreparedMesh> meshes;
    // Surfaces, and each one's material.
    std::map<uint64_t, std::pair<std::vector<std::shared_ptr<scene::Surface>>, std::vector<std::string>>> parts;
    std::set<std::string> failed; // replacements with a mesh that could not be made
    uint64_t bytes = 0;           // of the geometry
    // Any thread, with `mutex` guarding all of this.
    void add(ComposedMesh &&mesh, std::mutex &mutex);
  };
  // A mod's textures as its load read them: each file's low levels, and in full
  // the few that lights use.
  struct PreparedTextures {
    std::map<std::string, std::shared_ptr<scene::Texture>> previews, whole;
  };
  // The largest edge of the levels a mod's load reads of each texture file.
  inline constexpr uint32_t previewEdge = 128;
  // A mod ready to publish, made off the Present thread (prepareMod).
  struct PreparedMod {
    // A replacement: its attached lights (lights) and, once published, its
    // instances.
    struct Group {
      bool failed = false; // A mesh or material could not be made: not applied.
      std::vector<size_t> lights, instances;
      // The instances again, for scene instances kept of them: first those
      // without a draw distance, then the others with near ones together.
      std::vector<uint32_t> order;
    };
    // A material's stream state. Its textures are the low levels until it is
    // first drawn, and again after pressure lets it go.
    struct Streamed {
      std::string id;
      remixapi_MaterialHandle handle = nullptr;
      std::vector<std::string> paths;
      std::shared_ptr<uint8_t> use = std::make_shared<uint8_t>(0);
      uint64_t lastUse = 0;
      bool full = false, queued = false;
    };
    // Geometry the replacements draw, and each surface's material.
    struct Part {
      uint64_t key = 0;
      std::vector<std::shared_ptr<scene::Surface>> surfaces;
      std::vector<std::string> materials;
    };
    // The replacements' instances as they draw, all but their meshes' handles: a
    // mod can have a million, too many to go through one by one while a game runs.
    struct Instances {
      std::vector<remixapi_InstanceInfo> info;
      std::vector<uint32_t> part, blend; // of parts, of blends
      std::vector<uint64_t> origin;      // hash of the prim's path
      std::vector<uint32_t> bones;
      std::vector<float> distances; // ComposedMesh::drawDistance
      std::vector<bool> unbound;
    };
    std::vector<Part> parts;
    Instances instances;
    std::vector<remixapi_InstanceInfoBlendEXT> blends;
    PreparedTextures textures;
    std::map<std::string, Json> materials;
    std::map<std::string, Group> groups;
    std::vector<Json> lights;
    std::vector<Streamed> streamed;
  };
  PreparedMod prepareMod(const Snapshot &snapshot, PreparedMeshes &&meshes, PreparedTextures &&textures);
  remixapi_Transform transformed(const remixapi_Transform &delta, const remixapi_Transform &original);
  class Submission {
  public:
    explicit Submission(NativeResources &resources, const Snapshot &snapshot, uint64_t namespaceId,
                        bool applyMods = true);
    // A mod's replacements (/RootNode/meshes/mesh_<hash>, and the lights under
    // /RootNode/lights/light_<hash>). publish creates them; afterwards each
    // draws from its first draw on. A material starts on its textures' low
    // levels and takes the whole files once drawn (service).
    Submission(NativeResources &resources, PreparedMod &&mod, uint64_t namespaceId);
    ~Submission();
    // The textures its lights ask for by path, for as long as it lives; again
    // after NativeResources::invalidateTexturePaths.
    void cacheTextures();
    // Prepared: creates what it can until `deadline`. True once all is created.
    bool publish(std::chrono::steady_clock::time_point deadline);
    // Takes it apart, a little a call, until `deadline`; true once nothing is
    // left that needs the Present thread. Its scene instances stop drawing with
    // the first call. Geometry goes to `gone`, not freed here: a large mod's takes
    // most of a second.
    bool dismantle(std::chrono::steady_clock::time_point deadline,
                   std::vector<std::shared_ptr<const scene::Mesh>> &gone);
    // Prepared: whether the replacement at `root` draws. Always true otherwise.
    bool ready(const std::string &root) const;
    // Whether the replacement at root can be drawn whole this frame: with
    // keepStill, new geometry comes a part a frame, and until its turn the
    // host's own mesh stays. (Instances with a draw distance come one by one.)
    // at: where the draw is; of those that wait the nearest go first.
    bool affordable(const std::string &root, const remixapi_Transform &at);
    // Prepared, once a frame: pulls in the textures of the materials drawn
    // since, and with `pressure` (video memory is short) lets go of those of
    // materials not drawn for a while.
    void service(bool pressure);
    // Prepared: the mod material keys (scene's m_modMaterials) a material has,
    // kept up to date as its object changes.
    void setMaterialKeys(std::map<std::string, std::vector<uint64_t>> keys) { materialKeys_ = std::move(keys); }
    size_t materialCount() const { return streamed_.size(); }
    size_t materialsInFull() const { return materialsInFull_; }
    void retireAttachments();
    // For a host instance the runtime keeps (usd::SceneReplacements), asked with
    // its draw. While its replacement stands still it is held: it draws, lights
    // included, without being asked for again, until release.
    struct Still {
      uint64_t holder = 0;  // in: the host instance's handle (0: a draw of one frame)
      bool offered = false; // in: the draw of a scene instance, asked for before their replay
      bool allowed = true;  // in: false: nothing of it is kept (a rebased scene)
      bool held = false;    // out: held for `holder` from now on
      uint64_t kept = 0;    // out: what release takes
      uint64_t lost = 0;    // out: a holder whose place this draw took: release it
    };
    // `meshes`/`lights` select what of the subtree draws (mod part toggles).
    void draw(bool camera, float aspect, const remixapi_InstanceInfo *parent = nullptr, const std::string &root = "",
              bool meshes = true, bool lights = true, Still *still = nullptr);
    // Held no more. drawn: it was part of this frame already.
    void release(uint64_t kept, bool drawn);
    // Hides what is kept of draws that did not come this frame. Before the
    // replay: it leaves the picture with this frame.
    void hideUndrawn();
    // Once a frame, with the camera set and before the scene instances' replay:
    // kept instances come and go with their draw distances. settleKept does it
    // where nothing else has.
    void follow();
    void drawHeldLights() {
      for (const auto &[light, count] : held_lights_)
        resources_.drawLight(light);
    }
    size_t heldCount() const { return held_count_; }
    float lightScale() const { return lightScale_; }
    // What is held against what it should be, looked at one by one ("rtx.native.
    // scene.persistentStaticValidation"): null, or what is wrong.
    const char *checkHeld() const;
    // Prepared, once a frame after the host's draws and before the scene
    // instances' replay: replacements kept as scene instances (keepStill) whose
    // host draw did not come are hidden, and let go after a while. True while
    // any is kept.
    bool settleKept();
    size_t keptInstances() const { return kept_count_; }
    // Materials are created on first use; their textures load then unless
    // already cached (NativeResources::cacheTexturePath).
    remixapi_MaterialHandle materialHandle(const std::string &id);
    const std::vector<remixapi_InstanceInfo> &instances() const { return instances_; }
    // Multiplies the intensity of the lights it creates from now on (a mod's
    // light scale; attached lights are created each frame).
    void setLightScale(float scale) { lightScale_ = scale; }

  private:
    void clear();
    void material(const Json &);
    void mesh(const Json &);
    void mesh_group(const Json &, uint32_t);
    void add_instance(const Json &, remixapi_MeshHandle, uint32_t);
    void add_light(const Json &);
    using Group = PreparedMod::Group;
    using StreamedMaterial = PreparedMod::Streamed;
    // Whole files decoding off the Present thread for the materials named.
    struct Pull {
      std::vector<size_t> materials;
      std::vector<std::string> paths;
      std::vector<std::shared_ptr<scene::Texture>> textures;
    };
    void createStreamed(StreamedMaterial &, bool full);
    void publishPart(const PreparedMod::Part &);
    bool prepared_ = false;
    bool published_ = false;
    float lightScale_ = 1;
    // Until published: what is still to be made, and how far that is.
    std::vector<PreparedMod::Part> parts_;
    std::vector<remixapi_MeshHandle> part_meshes_; // null: could not be made
    std::vector<uint32_t> instance_parts_;
    size_t next_material_ = 0, next_part_ = 0, next_instance_ = 0;
    std::vector<uint64_t> leaving_; // dismantle: scene instances to destroy
    bool dismissed_ = false;
    std::map<std::string, Group> groups_;
    std::map<std::string, std::shared_ptr<scene::Texture>> previews_, whole_;
    std::map<std::string, std::weak_ptr<scene::Texture>> pulled_;
    std::map<std::string, std::vector<uint64_t>> materialKeys_;
    std::vector<StreamedMaterial> streamed_;
    std::vector<size_t> pull_queue_;                         // drawn, in the order first seen
    std::vector<size_t> pull_ready_;                         // decoded, not yet given their files
    std::vector<std::shared_ptr<scene::Texture>> pull_held_; // what pull_ready_ takes
    std::future<Pull> pull_;
    uint64_t frame_ = 0;
    size_t materialsInFull_ = 0;
    remixapi_LightHandle create_light(const Json &, const remixapi_Transform &);
    // A replacement whose host draw has stood still for a while: its instances
    // are scene instances (NativeResources::createRetained) and so part of the
    // persistent static set, instead of being described, resolved, sorted and
    // uploaded again every frame. Only those near enough to draw exist.
    //
    // Draw distances. A mod's instancers can have a million copies, few of them
    // near their distance's edge. The places of a replacement are looked at in
    // blocks; each look finds how far the camera may go before one of the block
    // can come or go (margin), and the block waits in due_ until it has gone
    // that far.
    struct Kept {
      struct Place {
        float at[3];     // world position
        float reach = 0; // ComposedMesh::drawDistance (0: none)
        uint64_t handle = 0;
      };
      static constexpr size_t block = 64;
      const Group *group = nullptr;
      uint64_t key = 0, parent = 0; // in kept_; the host instance's identity
      remixapi_Transform transform{};
      uint32_t flags = 0;
      remixapi_MaterialHandle material = nullptr;
      uint32_t still = 0; // frames without a change
      uint64_t frame = 0; // last drawn by the host
      bool whole = false; // drawn from the scene instances alone
      bool hidden = false;
      bool loose = false;                       // in loose_
      uint64_t holder = 0;                      // Still::holder while held
      uint64_t version = 0;                     // of its entries in due_
      std::vector<Place> places;                // by the group's order
      std::vector<remixapi_LightHandle> lights; // while held
    };
    // True: the kept instances draw this replacement this frame. False with
    // `part`: they draw a part of it, the places in kept_drawn_.
    bool keepStill(const remixapi_InstanceInfo &parent, const Group &group, uint64_t parentId, const float *eye,
                   Still *still, const Kept *&part);
    // Makes those of the blocks in due_next_ that have come within their
    // distance, the nearest first.
    void placeNearest(const float *eye);
    void letGo(Kept &kept);
    void show(Kept &kept, bool visible);
    void loosen(Kept &kept);
    // Looks at a block, or all of them: makes and drops scene instances. The
    // margin; negative: some have to wait for their share of a frame.
    float place(Kept &kept, size_t block, const float *eye, std::vector<uint64_t> &gone);
    void place(Kept &kept, const float *eye);
    void drop(const std::vector<uint64_t> &gone);
    void await(const Kept &kept, size_t block, float margin);
    std::vector<float> margins_;
    std::vector<uint8_t> kept_drawn_; // of the last part: by place
    void place(Kept &kept, size_t n);
    struct Due {
      double at; // of travelled_
      uint64_t kept, version;
      uint32_t block;
      bool operator<(const Due &other) const { return at > other.at; } // the next first
    };
    std::vector<Due> due_, due_next_; // a heap; those looked at now
    size_t due_sweep_ = 4096;         // its size at which outdated entries go
    double travelled_ = 0;            // by the camera, all its steps added up
    float last_eye_[3] = {};
    bool followed_ = false;
    uint64_t versions_ = 0;
    std::vector<Kept *> loose_; // not held: settleKept looks whether their draw came
    size_t held_count_ = 0;
    std::unordered_map<remixapi_LightHandle, uint32_t> held_lights_; // by how many
    std::unordered_map<uint64_t, Kept> kept_;                        // by host instance and replacement
    uint64_t kept_frame_ = 1;
    size_t kept_count_ = 0, kept_budget_ = 0;
    // With keepStill: meshes the graphics card has not had yet, by how much of
    // their geometry a frame may still bring (a camera cut to another part of
    // a world brought a gigabyte in one). Those past it wait for the next,
    // which takes the nearest first (serveWaiting).
    // (Bytes stand for the triangles as well: 90 of them a triangle, so 8 MB
    // are at most some 90,000 to build a structure of.)
    static constexpr int64_t freshPerFrame = 8ll << 20;
    // More while much waits: a thirtieth of it, up to this.
    static constexpr int64_t freshAtMost = 24ll << 20;
    // What has waited this many frames goes before all that has not.
    static constexpr uint32_t freshPatience = 60;
    std::unordered_set<remixapi_MeshHandle> drawn_meshes_;
    int64_t fresh_budget_ = freshPerFrame;
    bool fresh_taken_ = false; // this frame has brought some
    struct Waiting {
      float distance = 0; // from the camera, squared: the nearest of its draws
      remixapi_MeshHandle mesh = nullptr;
      const Group *group = nullptr; // or all of a replacement
    };
    std::unordered_map<const void *, Waiting> waiting_;
    std::unordered_map<const void *, uint32_t> waited_; // frames, of those that waited before
    // at: where it draws, squared: how far that is.
    void wait(Waiting one, const float *at);
    // Whether this frame can still bring so much. The first may be larger.
    bool affords(int64_t bytes) const { return fresh_budget_ > 0 && (bytes <= fresh_budget_ || !fresh_taken_); }
    int64_t freshBytes(const Waiting &one) const;
    bool affordable(remixapi_MeshHandle mesh, const float *at, float squared);
    void take(remixapi_MeshHandle mesh);
    void take(const Group &group);
    void serveWaiting();
    NativeResources &resources_;
    uint64_t namespace_;
    bool applyMods_;
    std::vector<uint64_t> instance_hashes_; // not prepared
    std::vector<float> instance_distances_; // ComposedMesh::drawDistance
    std::vector<uint32_t> instance_bones_; // bones an instance's skinned mesh needs
    // An instance whose mesh binds no material: replacing a host draw, it is
    // shaded with that draw's material (see draw).
    std::vector<bool> instance_unbound_;
    Json snapshot_;
    std::map<std::string, remixapi_MaterialHandle> materials_;
    std::map<std::string, Json> material_defs_;
    std::vector<remixapi_MeshHandle> meshes_;
    std::map<uint64_t, remixapi_MeshHandle> mesh_cache_;
    std::vector<remixapi_InstanceInfo> instances_;
    std::vector<remixapi_InstanceInfoBlendEXT> blend_states_;
    std::vector<uint32_t> instance_blends_;                                    // of blend_states_
    std::vector<std::pair<std::string, remixapi_Transform>> instance_origins_; // not prepared
    std::vector<uint64_t> instance_origin_hashes_; // of the first ones' ids so far; prepared: all
    std::vector<remixapi_LightHandle> lights_;
    std::vector<Json> light_origins_;
    std::set<remixapi_LightHandle> attached_lights_, used_attachments_;
    struct MadeLight {
      remixapi_Transform parent{};
      float scale = 1;
      remixapi_LightHandle handle = nullptr;
    };
    std::unordered_map<uint64_t, MadeLight> made_lights_; // by host instance and light
  };
} // namespace remix::usd
