#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "vmath.h"

// Humanoid bones the IK drives (VRM names).
enum HumanBone {
  HB_HIPS, HB_SPINE, HB_CHEST, HB_UPPER_CHEST, HB_NECK, HB_HEAD,
  HB_L_SHOULDER, HB_L_UPPER_ARM, HB_L_LOWER_ARM, HB_L_HAND, HB_L_MIDDLE,
  HB_R_SHOULDER, HB_R_UPPER_ARM, HB_R_LOWER_ARM, HB_R_HAND, HB_R_MIDDLE,
  HB_L_UPPER_LEG, HB_L_LOWER_LEG, HB_L_FOOT,
  HB_R_UPPER_LEG, HB_R_LOWER_LEG, HB_R_FOOT,
  HB_L_INDEX, HB_L_LITTLE, HB_R_INDEX, HB_R_LITTLE,  // proximals: give the palm's orientation
  HB_COUNT
};

// Where accessories go on a body (accessories.h).
enum WearSlot { SLOT_HEAD, SLOT_FACE, SLOT_NECK, SLOT_BACK, SLOT_LEFT_HAND, SLOT_RIGHT_HAND, SLOT_COUNT };

// A .glb / .vrm model: CPU-side mesh, materials, textures and skeleton. The renderer uploads
// it once; AvatarPose then animates it every frame.
struct AvatarModel {
  struct Vertex {
    float pos[3], nrm[3], uv[2];
    uint16_t joints[4];  // indices into the model's palette
    float weights[4];
  };
  static_assert(sizeof(Vertex) == 56, "vertex layout");
  struct Prim {
    uint32_t firstIndex, indexCount;
    int material;
  };
  struct Material {
    float color[4] = {1, 1, 1, 1};
    int image = -1;
    float alphaCutoff = 0;  // > 0: alpha-tested
  };
  struct Image {
    uint32_t w = 0, h = 0;
    std::vector<uint8_t> rgba;
  };
  struct Node {
    int parent = -1;
    Vec3 t;
    Quat r;
    Vec3 s{1, 1, 1};
  };
  // Palette entry: joint matrix = global(node) * inverseBind.
  struct PaletteEntry {
    int node;
    Mat4 inverseBind;
  };

  // VRMC_node_constraint (VRM 1.0): helper bones (sleeves, twist bones) that follow a source bone.
  struct Constraint {
    enum Type { ROLL, AIM, ROTATION } type;
    int node, source;
    float weight = 1;
    Vec3 axis{1, 0, 0};  // roll axis or aim axis, node-local
  };

  std::string name;
  std::vector<Constraint> constraints;  // in node order (parents first)
  std::vector<Vertex> vertices;
  std::vector<uint32_t> indices;
  std::vector<Prim> prims;
  std::vector<Material> materials;
  std::vector<Image> images;
  std::vector<Node> nodes;
  std::vector<int> order;  // parents before children
  std::vector<PaletteEntry> palette;
  std::vector<bool> headJoint;  // palette entries in the head region (hats, hair...), hidden for your own view
  int bones[HB_COUNT];
  bool humanoid = false;

  // Rest pose measurements in model space, filled by the loader.
  Vec3 up, forward, right;  // body axes
  float floorY = 0, topY = 0, eyeY = 0, headY = 0;  // along `up`
  Vec3 groundCenter;  // point on the floor below the head, model space
  float crownY = 0;             // top of the skull along `up` (topY includes ears and tall hair)
  float faceZ = 0, backZ = 0;   // face in front of the head joint, back behind the chest joint
  std::vector<Mat4> restJoints; // joint matrices of the rest pose (accessories are drawn with these)
  Vec3 boundsMin, boundsMax;    // rest pose, model space

  // Throws std::runtime_error.
  static std::unique_ptr<AvatarModel> load(const std::vector<uint8_t>& glb, const std::string& name);
};

// Tracking input for one person, world space (meters).
struct BodyInput {
  Vec3 headPos;
  Quat headRot;
  bool leftValid = false, rightValid = false;
  Vec3 leftPos, rightPos;   // grip poses
  Quat leftRot, rightRot;
  float floorY = 0;
  float worldScale = 1;     // avatar size multiplier (scene scale differences between people)
  float eyeHeight = 1.6f;   // the person's standing eye height, meters
};

// Animates an AvatarModel from head + hands: full-body IK for humanoids, rigid otherwise.
class AvatarPose {
 public:
  explicit AvatarPose(const AvatarModel* m);
  void update(const BodyInput& in, float dt);
  // Joint matrices for the renderer (palette order).
  const std::vector<Mat4>& joints() const { return joints_; }
  // With the head, for mirrors (same as joints() unless the head is hidden).
  const std::vector<Mat4>& fullJoints() const { return hideHead_ && m_->humanoid ? fullJoints_ : joints_; }
  void setHideHead(bool h) { hideHead_ = h; }
  // Accessory slot frame: +X right, +Y up, -Z forward (hands: the grip pose), scaled to the avatar.
  const Mat4& attach(int slot) const { return attach_[slot]; }
  Vec3 headTop() const { return headTop_; }

 private:
  void computeGlobals();
  Vec3 pos(int node) const { return global_[node].translation(); }
  Quat rot(int node) const { return global_[node].rotation(); }
  void setGlobalRot(int node, Quat q);
  void setGlobalPos(int node, Vec3 p);
  void aim(int node, int child, Vec3 target, float amount = 1);
  void twoBone(int upper, int lower, int end, Vec3 target, Vec3 pole);
  void applyConstraints();

  const AvatarModel* m_;
  std::vector<Vec3> t_;
  std::vector<Quat> r_;
  std::vector<Vec3> s_;
  std::vector<Mat4> global_;
  std::vector<Mat4> joints_, fullJoints_;
  Mat4 attach_[SLOT_COUNT];
  Mat4 root_ = Mat4::identity();
  float bodyYaw_ = 0;
  bool init_ = false;
  bool hideHead_ = false;
  Vec3 feet_[2], footFrom_[2], footTo_[2];
  float footT_[2] = {1, 1};
  Vec3 headTop_;
};
