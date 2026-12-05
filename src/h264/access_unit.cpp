#include "h264/access_unit.h"

#include <algorithm>

namespace wr::h264 {

namespace {

// §7.4.1.2.4: does slice `b` begin a different picture from slice `a`?
bool new_picture(const SliceHeader& a, const SliceHeader& b, const ParameterSets& params) {
  if (a.frame_num != b.frame_num || a.pps_id != b.pps_id) return true;
  if (a.field_pic != b.field_pic || a.bottom_field != b.bottom_field) return true;
  if ((a.nal_ref_idc == 0) != (b.nal_ref_idc == 0)) return true;
  if (a.idr() != b.idr()) return true;
  if (a.idr() && b.idr() && a.idr_pic_id != b.idr_pic_id) return true;
  auto pi = params.pps.find(b.pps_id);
  if (pi == params.pps.end()) return true;
  auto si = params.sps.find(pi->second.sps_id);
  if (si == params.sps.end()) return true;
  if (si->second.poc_type == 0 && (a.poc_lsb != b.poc_lsb || a.delta_poc_bottom != b.delta_poc_bottom)) return true;
  if (si->second.poc_type == 1 && (a.delta_poc[0] != b.delta_poc[0] || a.delta_poc[1] != b.delta_poc[1])) return true;
  return false;
}

bool starts_access_unit(int type) {
  return type == kNalAud || type == kNalSps || type == kNalPps || type == kNalSei || (type >= 14 && type <= 18);
}

}  // namespace

Stream analyze(const uint8_t* data, size_t size) {
  Stream s;
  std::vector<NalUnit> nals = split_annex_b(data, size);
  AccessUnit cur;
  bool open = false;              // `cur` has units
  SliceHeader last_slice;
  PocCounter poc;

  auto finish = [&](size_t end) {
    if (!open) return;
    cur.size = end - cur.offset;
    s.units.push_back(cur);
    cur = AccessUnit{};
    open = false;
  };
  auto begin = [&](const NalUnit& n) {
    cur.offset = n.offset - size_t(n.start_code);
    open = true;
  };

  for (const NalUnit& n : nals) {
    const size_t unit_start = n.offset - size_t(n.start_code);
    std::string err;
    if (n.forbidden_bit()) s.errors.push_back("unit at byte " + std::to_string(n.offset) + ": forbidden_zero_bit set");

    if (n.is_slice()) {
      auto h = parse_slice_header(n, s.params, &err);
      if (!h) {
        s.errors.push_back("slice at byte " + std::to_string(n.offset) + ": " + err);
        if (!open) begin(n);
        cur.nals.push_back(n);
        continue;
      }
      if (cur.slices > 0 && new_picture(last_slice, *h, s.params)) finish(unit_start);
      if (!open) begin(n);
      if (cur.slices == 0) {
        cur.first_slice = *h;
        cur.idr = h->idr();
        cur.qp = h->qp;
        cur.type = h->type;
        const Sps& sps = s.params.sps.at(s.params.pps.at(h->pps_id).sps_id);
        cur.poc = poc.next(*h, sps);
      } else if (h->type == SliceType::B || (h->type == SliceType::P && cur.type == SliceType::I)) {
        cur.type = h->type;
      }
      cur.slices++;
      cur.nals.push_back(n);
      last_slice = *h;
      continue;
    }

    // A non-picture unit after this access unit's picture begins the next one.
    if (starts_access_unit(n.type()) && cur.slices > 0) finish(unit_start);
    if (!open) begin(n);
    cur.nals.push_back(n);
    if (n.type() == kNalSps || n.type() == kNalPps) {
      if (!s.params.add(n, &err)) s.errors.push_back(std::string(nal_type_name(n.type())) + " at byte " +
                                                     std::to_string(n.offset) + ": " + err);
    }
    if (n.type() == kNalEndOfSequence || n.type() == kNalEndOfStream) finish(n.offset + n.size);
  }
  finish(size);

  // Display order: within each run from one IDR to the next, rank by POC.
  for (size_t i = 0; i < s.units.size();) {
    size_t j = i + 1;
    while (j < s.units.size() && !s.units[j].idr) j++;
    std::vector<size_t> order;
    for (size_t k = i; k < j; k++)
      if (s.units[k].has_picture()) order.push_back(k);
    std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) { return s.units[a].poc < s.units[b].poc; });
    for (size_t rank = 0; rank < order.size(); rank++) s.units[order[rank]].display_index = int(rank);
    i = j;
  }
  return s;
}

}  // namespace wr::h264
