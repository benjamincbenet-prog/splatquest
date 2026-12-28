#include "avatar_model.h"

#include "accessories.h"
#include "log.h"

#define CGLTF_IMPLEMENTATION
#include "../third_party/cgltf/cgltf.h"
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#include "../third_party/stb/stb_image.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <map>
#include <stdexcept>

namespace {

constexpr uint32_t MAX_TEXTURE = 1024;

std::string normalizeName(const char* raw) {
  std::string n;
  for (const char* p = raw ? raw : ""; *p; p++)
    if (isalnum(static_cast<unsigned char>(*p))) n += char(tolower(static_cast<unsigned char>(*p)));
  for (const char* pre : {"mixamorig", "jbip", "bip001", "bip01", "def", "armature"})
    if (n.rfind(pre, 0) == 0) n = n.substr(strlen(pre));
  return n;
}

// Bone names used by Mixamo, Ready Player Me, VRoid (J_Bip_*) and common rigs, after normalizeName.
const std::vector<std::vector<const char*>> kBoneNames = {
    {"hips", "pelvis", "chips"},
    {"spine", "cspine"},
    {"spine1", "chest", "cchest"},
    {"spine2", "upperchest", "cupperchest"},
    {"neck", "cneck"},
    {"head", "chead"},
    {"leftshoulder", "lshoulder", "shoulderl"},
    {"leftarm", "leftupperarm", "lupperarm", "upperarml", "arml"},
    {"leftforearm", "leftlowerarm", "llowerarm", "lowerarml", "forearml"},
    {"lefthand", "lhand", "handl"},
    {"lefthandmiddle1", "leftmiddleproximal", "lmiddle1", "middle1l", "finger2001l"},
    {"rightshoulder", "rshoulder", "shoulderr"},
    {"rightarm", "rightupperarm", "rupperarm", "upperarmr", "armr"},
    {"rightforearm", "rightlowerarm", "rlowerarm", "lowerarmr", "forearmr"},
    {"righthand", "rhand", "handr"},
    {"righthandmiddle1", "rightmiddleproximal", "rmiddle1", "middle1r", "finger2001r"},
    {"leftupleg", "leftupperleg", "lupperleg", "upperlegl", "thighl", "leftthigh"},
    {"leftleg", "leftlowerleg", "llowerleg", "lowerlegl", "calfl", "leftcalf", "leftknee", "shinl"},
    {"leftfoot", "lfoot", "footl"},
    {"rightupleg", "rightupperleg", "rupperleg", "upperlegr", "thighr", "rightthigh"},
    {"rightleg", "rightlowerleg", "rlowerleg", "lowerlegr", "calfr", "rightcalf", "rightknee", "shinr"},
    {"rightfoot", "rfoot", "footr"},
    {"lefthandindex1", "leftindexproximal", "lindex1", "index1l"},
    {"lefthandpinky1", "leftlittleproximal", "llittle1", "little1l", "pinky1l"},
    {"righthandindex1", "rightindexproximal", "rindex1", "index1r"},
    {"righthandpinky1", "rightlittleproximal", "rlittle1", "little1r", "pinky1r"},
};

// VRM humanoid bone names, in HumanBone order.
const char* kVrmNames[HB_COUNT] = {
    "hips", "spine", "chest", "upperChest", "neck", "head",
    "leftShoulder", "leftUpperArm", "leftLowerArm", "leftHand", "leftMiddleProximal",
    "rightShoulder", "rightUpperArm", "rightLowerArm", "rightHand", "rightMiddleProximal",
    "leftUpperLeg", "leftLowerLeg", "leftFoot", "rightUpperLeg", "rightLowerLeg", "rightFoot",
    "leftIndexProximal", "leftLittleProximal", "rightIndexProximal", "rightLittleProximal"};

int vrmBoneIndex(const std::string& n) {
  for (int i = 0; i < HB_COUNT; i++)
    if (n == kVrmNames[i]) return i;
  return -1;
}

// Reads humanoid bones from the VRM 1.0 (VRMC_vrm) or 0.x (VRM) extension JSON. Small scanner,
// enough for the shapes these extensions use.
void readVrmBones(const cgltf_data* d, int* bones) {
  for (cgltf_size e = 0; e < d->data_extensions_count; e++) {
    const std::string name = d->data_extensions[e].name ? d->data_extensions[e].name : "";
    const std::string js = d->data_extensions[e].data ? d->data_extensions[e].data : "";
    size_t hb = js.find("\"humanBones\"");
    if (hb == std::string::npos) continue;
    if (name == "VRMC_vrm") {
      // "humanBones": { "hips": { "node": 4 }, ... }
      size_t p = js.find('{', hb);
      int depth = 0;
      for (size_t i = p; i < js.size(); i++) {
        if (js[i] == '{') depth++;
        if (js[i] == '}' && --depth == 0) break;
        if (depth == 1 && js[i] == '"') {
          size_t end = js.find('"', i + 1);
          std::string bone = js.substr(i + 1, end - i - 1);
          size_t node = js.find("\"node\"", end);
          int b = vrmBoneIndex(bone);
          if (b >= 0 && node != std::string::npos) bones[b] = atoi(js.c_str() + js.find(':', node) + 1);
          i = end;
        }
      }
    } else if (name == "VRM") {
      // "humanBones": [ { "bone": "hips", "node": 4, ... }, ... ]
      size_t end = js.find(']', hb);
      for (size_t p = js.find("\"bone\"", hb); p != std::string::npos && p < end; p = js.find("\"bone\"", p + 1)) {
        size_t q1 = js.find('"', js.find(':', p) + 1), q2 = js.find('"', q1 + 1);
        int b = vrmBoneIndex(js.substr(q1 + 1, q2 - q1 - 1));
        size_t obj = js.rfind('{', p), close = js.find('}', p);
        size_t node = js.find("\"node\"", obj);
        if (b >= 0 && node != std::string::npos && node < close) bones[b] = atoi(js.c_str() + js.find(':', node) + 1);
      }
    }
  }
}

Vec3 parseAxis(const std::string& js, const char* key) {
  size_t k = js.find(key);
  if (k == std::string::npos) return {1, 0, 0};
  size_t q1 = js.find('"', js.find(':', k) + 1), q2 = js.find('"', q1 + 1);
  std::string v = js.substr(q1 + 1, q2 - q1 - 1);
  float sign = v.find("Negative") != std::string::npos ? -1.f : 1.f;
  char c = v.empty() ? 'X' : v.back();
  return c == 'Y' ? Vec3(0, sign, 0) : c == 'Z' ? Vec3(0, 0, sign) : Vec3(sign, 0, 0);
}

AvatarModel::Image decodeImage(const cgltf_image& img) {
  AvatarModel::Image out;
  if (!img.buffer_view) return out;
  const uint8_t* data = cgltf_buffer_view_data(img.buffer_view);
  int w, h, n;
  uint8_t* px = stbi_load_from_memory(data, int(img.buffer_view->size), &w, &h, &n, 4);
  if (!px) return out;
  out.w = uint32_t(w);
  out.h = uint32_t(h);
  out.rgba.assign(px, px + size_t(w) * h * 4);
  stbi_image_free(px);
  // Halve until it fits (box filter): avatar textures don't need more on a headset.
  while (out.w > MAX_TEXTURE || out.h > MAX_TEXTURE) {
    uint32_t nw = std::max(1u, out.w / 2), nh = std::max(1u, out.h / 2);
    std::vector<uint8_t> next(size_t(nw) * nh * 4);
    for (uint32_t y = 0; y < nh; y++)
      for (uint32_t x = 0; x < nw; x++)
        for (int c = 0; c < 4; c++) {
          uint32_t sx = std::min(out.w - 1, x * 2 + 1), sy = std::min(out.h - 1, y * 2 + 1);
          uint32_t sum = out.rgba[(size_t(y * 2) * out.w + x * 2) * 4 + c] + out.rgba[(size_t(y * 2) * out.w + sx) * 4 + c] +
                         out.rgba[(size_t(sy) * out.w + x * 2) * 4 + c] + out.rgba[(size_t(sy) * out.w + sx) * 4 + c];
          next[(size_t(y) * nw + x) * 4 + c] = uint8_t(sum / 4);
        }
    out.w = nw;
    out.h = nh;
    out.rgba.swap(next);
  }
  return out;
}

Mat4 toMat4(const float* m) {
  Mat4 r;
  memcpy(r.m, m, 64);
  return r;
}

float wrapAngle(float a) {
  while (a > 3.14159265f) a -= 6.2831853f;
  while (a < -3.14159265f) a += 6.2831853f;
  return a;
}

// Some exported files leave a skinned part (typically the eyes) far from the bones that move it,
// even many body heights away, which would ruin every measurement: the avatar would come out
// tiny. Parts moved by two or more bones are put back on them (move, turn about the vertical and
// scale so that the centers match the bones); others are collapsed out of sight.
void fixStrayMeshes(AvatarModel& m, const std::vector<Mat4>& g, const std::vector<Mat4>& jm) {
  float lo = 1e30f, hi = -1e30f;
  for (int b : m.bones)
    if (b >= 0) {
      float h = dot(g[size_t(b)].translation(), m.up);
      lo = std::min(lo, h);
      hi = std::max(hi, h);
    }
  const float reach = hi - lo;  // about feet to head
  if (!(reach > 0)) return;
  auto main = [](const AvatarModel::Vertex& v) { return v.joints[std::max_element(v.weights, v.weights + 4) - v.weights]; };
  auto skin = [&](const AvatarModel::Vertex& v) {
    Mat4 s;
    for (int e = 0; e < 16; e++) {
      s.m[e] = 0;
      for (int k = 0; k < 4; k++) s.m[e] += jm[v.joints[k]].m[e] * v.weights[k];
    }
    return s;
  };
  auto bone = [&](uint16_t j) { return g[size_t(m.palette[j].node)].translation(); };
  std::vector<bool> seen(m.vertices.size(), false);
  for (const AvatarModel::Prim& pr : m.prims) {
    std::vector<uint32_t> verts;
    for (uint32_t i = pr.firstIndex; i < pr.firstIndex + pr.indexCount; i++) {
      uint32_t v = m.indices[i];
      if (v < seen.size() && !seen[v]) seen[v] = true, verts.push_back(v);
    }
    struct Group { Vec3 sum{0, 0, 0}; size_t n = 0; };
    std::map<uint16_t, Group> groups;
    size_t stray = 0;
    for (uint32_t i : verts) {
      const AvatarModel::Vertex& v = m.vertices[i];
      Vec3 p = skin(v).point({v.pos[0], v.pos[1], v.pos[2]});
      Group& gr = groups[main(v)];
      gr.sum += p;
      gr.n++;
      stray += length(p - bone(main(v))) > 1.5f * reach;
    }
    if (stray * 2 <= verts.size()) continue;
    std::vector<std::pair<size_t, uint16_t>> order;
    for (auto& [j, gr] : groups) order.push_back({gr.n, j});
    std::sort(order.rbegin(), order.rend());
    bool placed = false;
    Vec3 from, to;
    Quat turn;
    float scale = 1;
    if (order.size() >= 2) {
      uint16_t a = order[0].second, b = order[1].second;
      from = groups[a].sum * (1.f / float(groups[a].n));
      to = bone(a);
      Vec3 d = groups[b].sum * (1.f / float(groups[b].n)) - from, e = bone(b) - to;
      scale = length(e) / std::max(1e-9f, length(d));
      Vec3 df = d - m.up * dot(d, m.up), ef = e - m.up * dot(e, m.up);
      if (length(df) > 0.5f * length(d) && length(ef) > 0.5f * length(e)) {
        turn = Quat::axisAngle(m.up, std::atan2(dot(cross(df, ef), m.up), dot(df, ef)));
        placed = true;
      }
    }
    for (uint32_t i : verts) {
      AvatarModel::Vertex& v = m.vertices[i];
      Mat4 s = skin(v), inv = s.inverse();
      Vec3 p = s.point({v.pos[0], v.pos[1], v.pos[2]});
      Vec3 q = inv.point(placed ? to + turn.rotate(p - from) * scale : bone(main(v)));
      Vec3 n = normalize(inv.dir(turn.rotate(s.dir({v.nrm[0], v.nrm[1], v.nrm[2]}))));
      v.pos[0] = q.x; v.pos[1] = q.y; v.pos[2] = q.z;
      v.nrm[0] = n.x; v.nrm[1] = n.y; v.nrm[2] = n.z;
    }
    LOGI("%s: a part was far from its bones; %s", m.name.c_str(), placed ? "moved it back" : "left it out");
  }
}

}  // namespace

// ------------------------------------------------------------------ loading

std::unique_ptr<AvatarModel> AvatarModel::load(const std::vector<uint8_t>& glb, const std::string& name) {
  cgltf_options opt{};
  cgltf_data* d = nullptr;
  if (cgltf_parse(&opt, glb.data(), glb.size(), &d) != cgltf_result_success) throw std::runtime_error("Not a valid glTF/GLB file");
  std::unique_ptr<cgltf_data, void (*)(cgltf_data*)> guard(d, cgltf_free);
  if (cgltf_load_buffers(&opt, d, nullptr) != cgltf_result_success)
    throw std::runtime_error("GLB buffers missing (external .gltf files aren't supported, use .glb)");

  // Uploaded files come from anywhere: refuse ones whose accessors run out of bounds.
  if (cgltf_validate(d) != cgltf_result_success) throw std::runtime_error("The model file is damaged");
  for (cgltf_size i = 0; i < d->extensions_required_count; i++)
    if (strstr(d->extensions_required[i], "draco") || strstr(d->extensions_required[i], "meshopt"))
      throw std::runtime_error("Compressed GLB files (Draco / meshopt) aren't supported; export without compression");

  auto m = std::make_unique<AvatarModel>();
  m->name = name;
  std::fill(std::begin(m->bones), std::end(m->bones), -1);

  // Nodes
  m->nodes.resize(d->nodes_count);
  for (cgltf_size i = 0; i < d->nodes_count; i++) {
    const cgltf_node& n = d->nodes[i];
    Node& o = m->nodes[i];
    o.parent = n.parent ? int(cgltf_node_index(d, n.parent)) : -1;
    if (n.has_matrix) {
      Mat4 mm = toMat4(n.matrix);
      o.t = mm.translation();
      o.r = mm.rotation();
      o.s = mm.axisLengths();
    } else {
      if (n.has_translation) o.t = Vec3(n.translation[0], n.translation[1], n.translation[2]);
      if (n.has_rotation) o.r = Quat(n.rotation[0], n.rotation[1], n.rotation[2], n.rotation[3]);
      if (n.has_scale) o.s = Vec3(n.scale[0], n.scale[1], n.scale[2]);
    }
  }
  for (size_t i = 0; i < m->nodes.size(); i++)
    if (m->nodes[i].parent < 0) m->order.push_back(int(i));
  for (size_t k = 0; k < m->order.size(); k++) {
    const cgltf_node& n = d->nodes[m->order[k]];
    for (cgltf_size c = 0; c < n.children_count; c++) m->order.push_back(int(cgltf_node_index(d, n.children[c])));
  }

  // Images and materials
  for (cgltf_size i = 0; i < d->images_count; i++) m->images.push_back(decodeImage(d->images[i]));
  for (cgltf_size i = 0; i < d->materials_count; i++) {
    const cgltf_material& mat = d->materials[i];
    Material o;
    if (mat.has_pbr_metallic_roughness) {
      memcpy(o.color, mat.pbr_metallic_roughness.base_color_factor, 16);
      const cgltf_texture* tex = mat.pbr_metallic_roughness.base_color_texture.texture;
      if (tex && tex->image) o.image = int(cgltf_image_index(d, tex->image));
    }
    if (mat.alpha_mode == cgltf_alpha_mode_mask) o.alphaCutoff = mat.alpha_cutoff > 0 ? mat.alpha_cutoff : 0.5f;
    else if (mat.alpha_mode == cgltf_alpha_mode_blend) o.alphaCutoff = 0.3f;
    if (o.image >= 0 && m->images[size_t(o.image)].rgba.empty()) o.image = -1;
    m->materials.push_back(o);
  }
  m->materials.push_back(Material{});  // default for primitives without one

  // Palette: one block per skin, then one entry per rigid mesh node.
  std::map<const cgltf_skin*, uint16_t> skinBase;
  for (cgltf_size i = 0; i < d->skins_count; i++) {
    const cgltf_skin& s = d->skins[i];
    skinBase[&s] = uint16_t(m->palette.size());
    for (cgltf_size j = 0; j < s.joints_count; j++) {
      float ib[16];
      if (!s.inverse_bind_matrices || !cgltf_accessor_read_float(s.inverse_bind_matrices, j, ib, 16)) {
        Mat4 id = Mat4::identity();
        memcpy(ib, id.m, 64);
      }
      m->palette.push_back({int(cgltf_node_index(d, s.joints[j])), toMat4(ib)});
    }
  }

  // Meshes
  for (cgltf_size ni = 0; ni < d->nodes_count; ni++) {
    const cgltf_node& node = d->nodes[ni];
    if (!node.mesh) continue;
    uint16_t base;
    bool skinned = node.skin != nullptr;
    if (skinned) {
      base = skinBase[node.skin];
    } else {
      base = uint16_t(m->palette.size());
      m->palette.push_back({int(ni), Mat4::identity()});
    }
    for (cgltf_size pi = 0; pi < node.mesh->primitives_count; pi++) {
      const cgltf_primitive& p = node.mesh->primitives[pi];
      if (p.type != cgltf_primitive_type_triangles) continue;
      const cgltf_accessor *pos = nullptr, *nrm = nullptr, *uv = nullptr, *jnt = nullptr, *wgt = nullptr;
      for (cgltf_size a = 0; a < p.attributes_count; a++) {
        const cgltf_attribute& at = p.attributes[a];
        if (at.type == cgltf_attribute_type_position) pos = at.data;
        else if (at.type == cgltf_attribute_type_normal) nrm = at.data;
        else if (at.type == cgltf_attribute_type_texcoord && at.index == 0) uv = at.data;
        else if (at.type == cgltf_attribute_type_joints && at.index == 0) jnt = at.data;
        else if (at.type == cgltf_attribute_type_weights && at.index == 0) wgt = at.data;
      }
      if (!pos) continue;
      uint32_t first = uint32_t(m->vertices.size());
      for (cgltf_size v = 0; v < pos->count; v++) {
        Vertex vx{};
        cgltf_accessor_read_float(pos, v, vx.pos, 3);
        vx.nrm[1] = 1;
        if (nrm) cgltf_accessor_read_float(nrm, v, vx.nrm, 3);
        if (uv) cgltf_accessor_read_float(uv, v, vx.uv, 2);
        if (skinned && jnt && wgt) {
          cgltf_uint j[4] = {0, 0, 0, 0};
          cgltf_accessor_read_uint(jnt, v, j, 4);
          cgltf_accessor_read_float(wgt, v, vx.weights, 4);
          float sum = vx.weights[0] + vx.weights[1] + vx.weights[2] + vx.weights[3];
          for (int k = 0; k < 4; k++) {
            vx.joints[k] = uint16_t(base + std::min<cgltf_size>(j[k], node.skin->joints_count - 1));
            vx.weights[k] = sum > 0 ? vx.weights[k] / sum : (k == 0 ? 1.f : 0.f);
          }
        } else {
          vx.joints[0] = vx.joints[1] = vx.joints[2] = vx.joints[3] = base;
          vx.weights[0] = 1;
        }
        m->vertices.push_back(vx);
      }
      Prim pr;
      pr.firstIndex = uint32_t(m->indices.size());
      if (p.indices) {
        for (cgltf_size k = 0; k < p.indices->count; k++) m->indices.push_back(first + uint32_t(cgltf_accessor_read_index(p.indices, k)));
      } else {
        for (cgltf_size k = 0; k < pos->count; k++) m->indices.push_back(first + uint32_t(k));
      }
      pr.indexCount = uint32_t(m->indices.size()) - pr.firstIndex;
      pr.material = p.material ? int(cgltf_material_index(d, p.material)) : int(m->materials.size()) - 1;
      m->prims.push_back(pr);
    }
  }
  if (m->prims.empty()) throw std::runtime_error("The model has no triangle meshes");
  if (m->palette.size() > 65535) throw std::runtime_error("Too many joints");

  // Humanoid bones: VRM metadata first, then common bone names.
  readVrmBones(d, m->bones);
  for (bool numbered : {false, true})  // second pass: Sketchfab appends "_<number>" to every bone's name
    for (cgltf_size i = 0; i < d->nodes_count; i++) {
      std::string raw = d->nodes[i].name ? d->nodes[i].name : "";
      if (numbered) {
        size_t us = raw.find_last_of('_');
        if (us == std::string::npos || us + 1 == raw.size() || raw.find_first_not_of("0123456789", us + 1) != std::string::npos) continue;
        raw.resize(us);
      }
      std::string n = normalizeName(raw.c_str());
      for (int b = 0; b < HB_COUNT; b++)
        if (m->bones[b] < 0)
          for (const char* cand : kBoneNames[b])
            if (n == cand) m->bones[b] = int(i);
    }
  for (int b = 0; b < HB_COUNT; b++)
    if (m->bones[b] >= int(m->nodes.size())) m->bones[b] = -1;
  for (int i : m->order) {
    const cgltf_node& n = d->nodes[size_t(i)];
    for (cgltf_size e = 0; e < n.extensions_count; e++) {
      if (!n.extensions[e].name || strcmp(n.extensions[e].name, "VRMC_node_constraint") != 0 || !n.extensions[e].data) continue;
      const std::string js = n.extensions[e].data;
      Constraint c;
      c.node = i;
      if (js.find("\"roll\"") != std::string::npos) {
        c.type = Constraint::ROLL;
        c.axis = parseAxis(js, "\"rollAxis\"");
      } else if (js.find("\"aim\"") != std::string::npos) {
        c.type = Constraint::AIM;
        c.axis = parseAxis(js, "\"aimAxis\"");
      } else if (js.find("\"rotation\"") != std::string::npos) {
        c.type = Constraint::ROTATION;
      } else {
        continue;
      }
      size_t src = js.find("\"source\""), w = js.find("\"weight\"");
      if (src == std::string::npos) continue;
      c.source = atoi(js.c_str() + js.find(':', src) + 1);
      if (w != std::string::npos) c.weight = float(atof(js.c_str() + js.find(':', w) + 1));
      if (c.source >= 0 && c.source < int(m->nodes.size())) m->constraints.push_back(c);
    }
  }

  m->humanoid = m->bones[HB_HIPS] >= 0 && m->bones[HB_HEAD] >= 0 && m->bones[HB_L_UPPER_ARM] >= 0 &&
                m->bones[HB_L_LOWER_ARM] >= 0 && m->bones[HB_L_HAND] >= 0 && m->bones[HB_R_UPPER_ARM] >= 0 &&
                m->bones[HB_R_LOWER_ARM] >= 0 && m->bones[HB_R_HAND] >= 0;

  // Rest pose measurements.
  std::vector<Mat4> g(m->nodes.size());
  for (int i : m->order) {
    const Node& n = m->nodes[size_t(i)];
    Mat4 l = Mat4::trs3(n.t, n.r, n.s);
    g[size_t(i)] = n.parent >= 0 ? g[size_t(n.parent)] * l : l;
  }
  auto P = [&](int b) { return g[size_t(m->bones[b])].translation(); };
  if (m->humanoid) {
    m->up = normalize(P(HB_HEAD) - P(HB_HIPS));
    Vec3 r = P(HB_R_UPPER_ARM) - P(HB_L_UPPER_ARM);
    r = normalize(r - m->up * dot(r, m->up));
    m->right = r;
    m->forward = normalize(cross(m->up, m->right));
  } else {
    m->up = Vec3(0, 1, 0);
    m->forward = Vec3(0, 0, 1);  // glTF models face +Z
    m->right = Vec3(-1, 0, 0);
  }
  std::vector<Mat4> jm(m->palette.size());
  for (size_t i = 0; i < jm.size(); i++) jm[i] = g[size_t(m->palette[i].node)] * m->palette[i].inverseBind;
  if (m->humanoid) fixStrayMeshes(*m, g, jm);
  float lo = 1e30f, hi = -1e30f;
  Vec3 cMin(1e30f, 1e30f, 1e30f), cMax(-1e30f, -1e30f, -1e30f);
  size_t step = std::max<size_t>(1, m->vertices.size() / 20000);
  for (size_t i = 0; i < m->vertices.size(); i += step) {
    const Vertex& v = m->vertices[i];
    Vec3 p(0, 0, 0), src(v.pos[0], v.pos[1], v.pos[2]);
    for (int k = 0; k < 4; k++)
      if (v.weights[k] > 0) p += jm[v.joints[k]].point(src) * v.weights[k];
    float h = dot(p, m->up);
    lo = std::min(lo, h);
    hi = std::max(hi, h);
    cMin = Vec3(std::min(cMin.x, p.x), std::min(cMin.y, p.y), std::min(cMin.z, p.z));
    cMax = Vec3(std::max(cMax.x, p.x), std::max(cMax.y, p.y), std::max(cMax.z, p.z));
  }
  m->restJoints = jm;
  m->boundsMin = cMin;
  m->boundsMax = cMax;
  m->floorY = lo;
  m->topY = hi;
  Vec3 headP = m->humanoid ? P(HB_HEAD) : (cMin + cMax) * 0.5f;
  if (m->humanoid) {
    m->headY = dot(headP, m->up);
    m->eyeY = m->headY + 0.35f * (hi - m->headY);
    for (cgltf_size i = 0; i < d->nodes_count; i++) {  // better: the eye bones, if it has them
      std::string raw = d->nodes[i].name ? d->nodes[i].name : "";
      size_t us = raw.find_last_not_of("0123456789");
      if (us != std::string::npos && us + 1 < raw.size() && raw[us] == '_') raw.resize(us);
      std::string n = normalizeName(raw.c_str());
      if (n != "lefteye" && n != "eyel" && n != "leye") continue;
      float y = dot(g[i].translation(), m->up);
      if (y > m->headY && y < hi) m->eyeY = y;
      break;
    }
  } else {
    m->eyeY = lo + 0.93f * (hi - lo);
    m->headY = m->eyeY;
  }
  // Where hats, glasses and backpacks go: probe the mesh near the head and chest axes.
  m->crownY = hi;
  if (m->humanoid) {
    float height = hi - lo, crown = -1e30f, face = 0, back = 0;
    int chestBone = m->bones[HB_UPPER_CHEST] >= 0 ? HB_UPPER_CHEST : m->bones[HB_CHEST] >= 0 ? HB_CHEST
                    : m->bones[HB_SPINE] >= 0 ? HB_SPINE : HB_HIPS;
    Vec3 chestP = P(chestBone);
    for (const Vertex& v : m->vertices) {
      Vec3 p(0, 0, 0), src(v.pos[0], v.pos[1], v.pos[2]);
      for (int k = 0; k < 4; k++)
        if (v.weights[k] > 0) p += jm[v.joints[k]].point(src) * v.weights[k];
      Vec3 h = p - headP, c = p - chestP;
      float hu = dot(h, m->up), hr = std::fabs(dot(h, m->right)), hf = dot(h, m->forward);
      if (hr < 0.03f * height && std::fabs(hf) < 0.05f * height) crown = std::max(crown, dot(p, m->up));
      if (hr < 0.03f * height && std::fabs(hu - (m->eyeY - m->headY)) < 0.015f * height) face = std::max(face, hf);
      if (std::fabs(dot(c, m->right)) < 0.05f * height && std::fabs(dot(c, m->up)) < 0.05f * height)
        back = std::max(back, -dot(c, m->forward));
    }
    if (crown > m->headY) m->crownY = crown;
    m->faceZ = std::min(face, 0.2f * height);
    m->backZ = std::min(back, 0.2f * height);
  }
  m->groundCenter = headP - m->up * (dot(headP, m->up) - lo);
  // Head region: joints from just below the head bone up, close to the head's axis. Hiding
  // these (not just the head bone's subtree) also catches hats and hair rigged elsewhere.
  m->headJoint.assign(m->palette.size(), false);
  if (m->humanoid) {
    float height = hi - lo;
    int neck = m->bones[HB_NECK] >= 0 ? m->bones[HB_NECK] : m->bones[HB_HEAD];
    float neckH = dot(g[size_t(neck)].translation(), m->up);
    for (size_t i = 0; i < m->palette.size(); i++) {
      Vec3 p = g[size_t(m->palette[i].node)].translation();
      Vec3 d = p - headP;
      Vec3 side = d - m->up * dot(d, m->up);
      m->headJoint[i] = dot(p, m->up) > neckH + 0.02f * height && length(side) < 0.18f * height;
    }
  }
  if (hi - lo < 1e-4f) throw std::runtime_error("The model is empty");
  return m;
}

// ------------------------------------------------------------------ posing

AvatarPose::AvatarPose(const AvatarModel* m) : m_(m) {
  size_t n = m->nodes.size();
  t_.resize(n);
  r_.resize(n);
  s_.resize(n);
  global_.resize(n);
  joints_.resize(m->palette.size());
  fullJoints_.resize(m->palette.size());
  for (Mat4& a : attach_) a = Mat4::identity();
}

void AvatarPose::computeGlobals() {
  for (int i : m_->order) {
    Mat4 l = Mat4::trs3(t_[size_t(i)], r_[size_t(i)], s_[size_t(i)]);
    int p = m_->nodes[size_t(i)].parent;
    global_[size_t(i)] = (p >= 0 ? global_[size_t(p)] : root_) * l;
  }
}

void AvatarPose::setGlobalRot(int node, Quat q) {
  int p = m_->nodes[size_t(node)].parent;
  Quat parent = p >= 0 ? rot(p) : root_.rotation();
  r_[size_t(node)] = (parent.conj() * q).normalized();
  computeGlobals();
}

void AvatarPose::setGlobalPos(int node, Vec3 pos) {
  int p = m_->nodes[size_t(node)].parent;
  t_[size_t(node)] = (p >= 0 ? global_[size_t(p)] : root_).inverse().point(pos);
  computeGlobals();
}

// Rotates `node` so that `child` moves toward `target` (fraction `amount` of the way).
void AvatarPose::aim(int node, int child, Vec3 target, float amount) {
  Vec3 cur = pos(child) - pos(node), want = target - pos(node);
  if (dot(cur, cur) < 1e-10f || dot(want, want) < 1e-10f) return;
  Quat d = Quat::slerp(Quat(), Quat::fromTo(cur, want), amount);
  setGlobalRot(node, d * rot(node));
}

void AvatarPose::twoBone(int upper, int lower, int end, Vec3 target, Vec3 pole) {
  Vec3 s = pos(upper);
  float a = length(pos(lower) - s), b = length(pos(end) - pos(lower));
  Vec3 d = target - s;
  float dist = std::clamp(length(d), std::fabs(a - b) + 1e-4f, (a + b) * 0.999f);
  Vec3 dn = normalize(d);
  float x = (a * a - b * b + dist * dist) / (2 * dist);
  float h = std::sqrt(std::max(0.f, a * a - x * x));
  Vec3 pp = pole - dn * dot(pole, dn);
  if (dot(pp, pp) < 1e-8f) pp = Vec3(0, 1, 0) - dn * dn.y;
  pp = normalize(pp);
  aim(upper, lower, s + dn * x + pp * h);
  aim(lower, end, s + dn * dist);
}

// VRMC_node_constraint, following the VRM 1.0 spec formulas.
void AvatarPose::applyConstraints() {
  for (const AvatarModel::Constraint& c : m_->constraints) {
    Quat dstRest = m_->nodes[size_t(c.node)].r, srcRest = m_->nodes[size_t(c.source)].r;
    Quat target;
    if (c.type == AvatarModel::Constraint::AIM) {
      int p = m_->nodes[size_t(c.node)].parent;
      Quat parentWorld = p >= 0 ? rot(p) : root_.rotation();
      Vec3 from = (parentWorld * dstRest).rotate(c.axis);
      Vec3 to = pos(c.source) - pos(c.node);
      if (dot(to, to) < 1e-12f) continue;
      Quat world = Quat::slerp(Quat(), Quat::fromTo(from, to), c.weight) * parentWorld * dstRest;
      target = (parentWorld.conj() * world).normalized();
    } else {
      Quat delta = srcRest.conj() * r_[size_t(c.source)];
      if (c.type == AvatarModel::Constraint::ROTATION) {
        target = dstRest * Quat::slerp(Quat(), delta, c.weight);
      } else {
        Quat inParent = srcRest * delta * srcRest.conj();
        Quat inDst = dstRest.conj() * inParent * dstRest;
        Vec3 to = inDst.rotate(c.axis);
        Quat twist = Quat::fromTo(c.axis, to).conj() * inDst;
        target = Quat::slerp(dstRest, dstRest * twist, c.weight);
      }
    }
    r_[size_t(c.node)] = target.normalized();
    computeGlobals();
  }
}

void AvatarPose::update(const BodyInput& in, float dt) {
  const AvatarModel& m = *m_;
  for (size_t i = 0; i < m.nodes.size(); i++) {
    t_[i] = m.nodes[i].t;
    r_[i] = m.nodes[i].r;
    s_[i] = m.nodes[i].s;
  }

  // Body turns with the head, lagging behind small turns.
  float headYaw = yawOf(in.headRot);
  if (!init_) bodyYaw_ = headYaw;
  float diff = wrapAngle(headYaw - bodyYaw_);
  const float LIMIT = 0.8f;
  if (std::fabs(diff) > LIMIT) bodyYaw_ += diff - (diff > 0 ? LIMIT : -LIMIT);
  bodyYaw_ = wrapAngle(bodyYaw_ + wrapAngle(headYaw - bodyYaw_) * std::min(1.f, dt * 1.5f));
  Quat B = Quat::axisAngle({0, 1, 0}, bodyYaw_);

  // Model space -> body space (right = +X, up = +Y, forward = -Z), feet at the origin,
  // scaled so the avatar's eyes are at the person's eye height.
  Mat4 axes = Mat4::identity();
  Vec3 rows[3] = {m.right, m.up, -m.forward};
  for (int r = 0; r < 3; r++) {
    axes.at(r, 0) = (&rows[r].x)[0];
    axes.at(r, 1) = (&rows[r].x)[1];
    axes.at(r, 2) = (&rows[r].x)[2];
  }
  Quat A = axes.rotation();
  float scale = in.worldScale * in.eyeHeight / std::max(0.05f, m.eyeY - m.floorY);
  Vec3 headJoint = in.headPos + in.headRot.rotate(Vec3(0, -0.09f, 0.08f) * in.worldScale);
  Vec3 rootPos(headJoint.x, in.floorY, headJoint.z);
  root_ = Mat4::trs(rootPos, B, scale) * Mat4::trs({0, 0, 0}, A, 1) * Mat4::trs(-m.groundCenter, Quat(), 1);
  computeGlobals();

  if (!m.humanoid) {
    for (size_t i = 0; i < joints_.size(); i++) joints_[i] = global_[size_t(m.palette[i].node)] * m.palette[i].inverseBind;
    headTop_ = rootPos + Vec3(0, (m.topY - m.floorY) * scale, 0);
    // No skeleton: place items around the eyes as on the simple avatar, hats on top of the model.
    const float fit = in.worldScale * in.eyeHeight / 1.6f;
    for (int s = 0; s < SLOT_COUNT; s++) attach_[s] = simpleAttach(in, s);
    attach_[SLOT_HEAD] = Mat4::trs(headTop_, B, fit);
    init_ = true;
    return;
  }

  const int* hb = m.bones;
  Quat rest[HB_COUNT];
  Vec3 restPos[HB_COUNT];
  for (int b = 0; b < HB_COUNT; b++)
    if (hb[b] >= 0) {
      rest[b] = rot(hb[b]);
      restPos[b] = pos(hb[b]);
    }
  Quat bInv = B.conj();
  Quat rel = (in.headRot * bInv).normalized();  // head rotation relative to the body

  // Crouch: lower the hips by however far the head is below its standing height.
  float dy = headJoint.y - restPos[HB_HEAD].y;
  if (dy < 0) {
    float hipsH = restPos[HB_HIPS].y - in.floorY;
    setGlobalPos(hb[HB_HIPS], restPos[HB_HIPS] + Vec3(0, std::max(dy, -0.6f * hipsH), 0));
  }

  // Spine: bend so the neck reaches where the head needs it.
  int neck = hb[HB_NECK] >= 0 ? hb[HB_NECK] : hb[HB_HEAD];
  Vec3 headOff = restPos[HB_HEAD] - pos(neck);
  Vec3 neckTarget = headJoint - rel.rotate(headOff);
  std::vector<int> spine;
  for (int b : {HB_SPINE, HB_CHEST, HB_UPPER_CHEST})
    if (hb[b] >= 0 && hb[b] != neck) spine.push_back(hb[b]);
  for (size_t i = 0; i < spine.size(); i++) aim(spine[i], neck, neckTarget, 1.f / float(spine.size() - i));

  // Head and neck follow the headset.
  if (hb[HB_NECK] >= 0) setGlobalRot(hb[HB_NECK], Quat::slerp(rot(hb[HB_NECK]), rel * rest[HB_NECK], 0.4f));
  setGlobalRot(hb[HB_HEAD], rel * rest[HB_HEAD]);
  // Name tags float a little above the top of the head.
  headTop_ = pos(hb[HB_HEAD]) + Vec3(0, (m.topY - m.headY) * scale + 0.1f, 0);
  // Arms: two-bone IK to the controllers, hands take the controller orientation.
  for (int side = 0; side < 2; side++) {
    int up = hb[side ? HB_R_UPPER_ARM : HB_L_UPPER_ARM], lo = hb[side ? HB_R_LOWER_ARM : HB_L_LOWER_ARM];
    int hand = hb[side ? HB_R_HAND : HB_L_HAND], mid = hb[side ? HB_R_MIDDLE : HB_L_MIDDLE];
    float sx = side ? 1.f : -1.f;
    bool valid = side ? in.rightValid : in.leftValid;
    Vec3 gripPos = side ? in.rightPos : in.leftPos;
    Quat gripRot = side ? in.rightRot : in.leftRot;
    Vec3 pole = B.rotate(Vec3(sx * 0.6f, -1.f, 0.5f));
    if (!valid) {
      // Arms hang at the sides.
      float len = length(pos(lo) - pos(up)) + length(pos(hand) - pos(lo));
      twoBone(up, lo, hand, pos(up) + B.rotate(Vec3(sx * 0.12f * len, -0.95f * len, 0.05f * len)), pole);
      continue;
    }
    // OpenXR grip pose: -Z runs through the closed fist from little finger to thumb, the palm
    // faces +X (left hand) / -X (right hand), so the fingers (wrist -> knuckles) point along -Y
    // and the wrist sits behind the grip along +Y.
    Vec3 wrist = gripPos + gripRot.rotate(Vec3(0, 0.07f, 0) * in.worldScale);
    twoBone(up, lo, hand, wrist, pole);
    int hb0 = side ? HB_R_HAND : HB_L_HAND;
    Vec3 f = mid >= 0 ? restPos[side ? HB_R_MIDDLE : HB_L_MIDDLE] - restPos[hb0]
                      : restPos[hb0] - restPos[side ? HB_R_LOWER_ARM : HB_L_LOWER_ARM];
    f = normalize(bInv.rotate(f));
    // Rest palm normal (out of the palm), from the index and little finger knuckles; palms down
    // if the rig doesn't have them.
    int ix = side ? HB_R_INDEX : HB_L_INDEX, lt = side ? HB_R_LITTLE : HB_L_LITTLE;
    Vec3 n(0, -1, 0);
    if (hb[ix] >= 0 && hb[lt] >= 0) {
      Vec3 across = bInv.rotate(restPos[ix] - restPos[lt]);
      n = side ? cross(across, f) : cross(f, across);
    }
    n = normalize(n - f * dot(n, f));
    // Rotation taking (fingers, palm normal) at rest to (-Y, +-X) in the grip frame.
    Vec3 tf(0, -1, 0), tn(side ? -1.f : 1.f, 0, 0);
    Vec3 a3 = cross(f, n), b3 = cross(tf, tn);
    Mat4 ma = Mat4::identity(), mb = Mat4::identity();
    for (int r = 0; r < 3; r++) {
      ma.at(r, 0) = (&f.x)[r]; ma.at(r, 1) = (&n.x)[r]; ma.at(r, 2) = (&a3.x)[r];
      mb.at(r, 0) = (&tf.x)[r]; mb.at(r, 1) = (&tn.x)[r]; mb.at(r, 2) = (&b3.x)[r];
    }
    Mat4 maT = Mat4::identity();
    for (int r = 0; r < 3; r++)
      for (int c2 = 0; c2 < 3; c2++) maT.at(r, c2) = ma.at(c2, r);
    Quat c = (mb * maT).rotation();
    setGlobalRot(hand, (gripRot * c * bInv * rest[hb0]).normalized());
  }

  // Legs: feet stay planted and step when the body moves away from them.
  for (int side = 0; side < 2; side++) {
    int ul = hb[side ? HB_R_UPPER_LEG : HB_L_UPPER_LEG], ll = hb[side ? HB_R_LOWER_LEG : HB_L_LOWER_LEG];
    int foot = hb[side ? HB_R_FOOT : HB_L_FOOT];
    if (ul < 0 || ll < 0 || foot < 0) continue;
    Vec3 neutral = restPos[side ? HB_R_FOOT : HB_L_FOOT];
    if (!init_) {
      feet_[side] = neutral;
      footT_[side] = 1;
    }
    Vec3 off = neutral - feet_[side];
    off.y = 0;
    bool otherStepping = footT_[1 - side] < 1;
    if (footT_[side] >= 1 && !otherStepping && length(off) > 0.22f * scale * (m.eyeY - m.floorY) / 1.6f) {
      footFrom_[side] = feet_[side];
      footTo_[side] = neutral + off * -0.2f;
      footT_[side] = 0;
    }
    if (footT_[side] < 1) {
      footT_[side] = std::min(1.f, footT_[side] + dt / 0.25f);
      float t = footT_[side];
      feet_[side] = footFrom_[side] + (footTo_[side] - footFrom_[side]) * t;
      feet_[side].y = neutral.y + std::sin(t * 3.14159265f) * 0.08f * scale;
    } else {
      feet_[side].y = neutral.y;
    }
    float sx = side ? 1.f : -1.f;
    twoBone(ul, ll, foot, feet_[side], B.rotate(Vec3(sx * 0.15f, 0, -1)));
    setGlobalRot(foot, rest[side ? HB_R_FOOT : HB_L_FOOT]);
  }

  applyConstraints();
  auto computeJoints = [&](std::vector<Mat4>& out) {
    for (size_t i = 0; i < out.size(); i++) out[i] = global_[size_t(m.palette[i].node)] * m.palette[i].inverseBind;
  };
  computeJoints(joints_);

  // Accessory slots, before the head is hidden.
  const float fit = in.worldScale * in.eyeHeight / 1.6f;
  Vec3 headP = pos(hb[HB_HEAD]);
  attach_[SLOT_HEAD] = Mat4::trs(headP + in.headRot.rotate({0, (m.crownY - m.headY) * scale, 0}), in.headRot, fit);
  attach_[SLOT_FACE] = Mat4::trs(headP + in.headRot.rotate({0, (m.eyeY - m.headY) * scale, -m.faceZ * scale}), in.headRot, fit);
  int chest = hb[HB_UPPER_CHEST] >= 0 ? HB_UPPER_CHEST : hb[HB_CHEST] >= 0 ? HB_CHEST : hb[HB_SPINE] >= 0 ? HB_SPINE : HB_HIPS;
  Quat chestRot = (rot(hb[chest]) * rest[chest].conj() * B).normalized();
  attach_[SLOT_NECK] = Mat4::trs(pos(neck), chestRot, fit);
  attach_[SLOT_BACK] = Mat4::trs(pos(hb[chest]) + chestRot.rotate({0, 0, m.backZ * scale}), chestRot, fit);
  attach_[SLOT_LEFT_HAND] = in.leftValid ? Mat4::trs(in.leftPos, in.leftRot, fit) : Mat4::trs(pos(hb[HB_L_HAND]), B, fit);
  attach_[SLOT_RIGHT_HAND] = in.rightValid ? Mat4::trs(in.rightPos, in.rightRot, fit) : Mat4::trs(pos(hb[HB_R_HAND]), B, fit);

  if (hideHead_) {
    fullJoints_ = joints_;  // mirrors still show the head
    s_[size_t(hb[HB_HEAD])] = Vec3(1e-3f, 1e-3f, 1e-3f);
    computeGlobals();
    computeJoints(joints_);
    // Collapse the whole head region to a point so nothing sits in front of your eyes.
    Mat4 gone = Mat4::trs(headP, Quat(), 0);
    for (size_t i = 0; i < joints_.size(); i++)
      if (m.headJoint[i]) joints_[i] = gone;
  }
  init_ = true;
}
