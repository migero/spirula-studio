#pragma once

// TrackRecon -- a reconstruction built straight from the SLAM camera track the
// frames step left in <workspace>/tracks/: every extracted view's pose comes
// from the track (sfm/map/TrackPriors.h's arithmetic), the intrinsics from the
// view layout, and the sparse map the tracker grew is the 3D seed. No
// features, no matching, no mapper: the model is written as sparse/<chunk>,
// one numbered COLMAP model per track chunk, through sfm::writeModels.
//
// The tracker's per-chunk map points ride beside the track file itself as
// <track>.points.ply, written as the track is (write_track_points_ply below):
// chunk-local coordinates, tagged with their chunk.

#include <functional>
#include <string>
#include <vector>

#include "sfm/geometry/LinAlg.h"

namespace sfm::slam {
struct Trajectory;
}

namespace app {

// The tracker's sparse map, per chunk, as a binary little-endian PLY: float x
// y z, uchar red green blue, int chunk. Points are in their chunk's own frame,
// no display shift, coloured mid grey.
bool write_track_points_ply(const std::string& path, const sfm::slam::Trajectory& tr,
                            const std::vector<std::vector<sfm::Vec3>>& chunk_points);

// `images_dir` holds the extracted views in cam0/, cam1/ ... folder order and
// `track_path` is the spirula-track file those frames were planned from; one
// model per track chunk under `sparse_dir`, via sfm::writeModels.
bool build_slam_reconstruction(const std::string& images_dir, const std::string& track_path,
                               const std::string& sparse_dir,
                               const std::function<void(const std::string&)>& log,
                               std::string& error);

}  // namespace app
