#pragma once
#include <memory>
#include <string>
#include <vector>

#include "avatar_model.h"

// Things avatars wear: .glb models attached to a body slot, with a small fit adjustment.
struct WearItem {
  std::string location;  // our own: path, URL or "builtin-..." (empty for other people's)
  std::string hash;      // content hash (or "builtin-..."), empty until loaded
  int slot = SLOT_HEAD;
  float scale = 1;       // on top of the automatic fit
  float up = 0, fwd = 0; // meters
  int turn = 0;          // degrees about the item's up axis
};

constexpr size_t MAX_WORN = 8;
extern const char* kSlotNames[SLOT_COUNT];

// Models that ship with the app, so there's something to wear without a server.
const std::vector<std::string>& builtinAccessories();  // "builtin-top-hat", ...
std::unique_ptr<AvatarModel> makeBuiltinAccessory(const std::string& id);  // null if unknown

// Sensible first slot, guessed from the file name.
int defaultSlot(const std::string& name);

// "slot,scale,up,fwd,turn": the part shared by settings and room profiles.
std::string wearFit(const WearItem& w);
bool parseWearFit(const std::string& text, WearItem& w);  // clamps; false if malformed

// Room profile value: "hash,slot,scale,up,fwd,turn;..."
std::string encodeWear(const std::vector<WearItem>& items);
std::vector<WearItem> decodeWear(const std::string& text);

// Model space -> world for an item worn at `attach` (AvatarPose::attach or simpleAttach).
Mat4 wearMatrix(const AvatarModel& m, const WearItem& w, const Mat4& attach);

// Slots of the simple (head, torso and hands) avatar.
Mat4 simpleAttach(const BodyInput& in, int slot);
