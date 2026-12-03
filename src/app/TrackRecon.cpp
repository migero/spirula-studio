// TrackRecon.cpp -- see TrackRecon.h.

#include "app/TrackRecon.h"

#include "sfm/Pipeline.h"
#include "sfm/core/Camera.h"
#include "sfm/core/Pose.h"
#include "sfm/slam/Trajectory.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace app {

namespace {

using sfm::Mat3;
using sfm::Vec3;
using sfm::mul;
using sfm::transpose;

// M_PI is not portable under MSVC without _USE_MATH_DEFINES (ColmapParser.cpp).
constexpr double kPi = 3.14159265358979323846;

constexpr size_t kFisheyeViews = 2;  // two 190-degree equidistant fisheyes
constexpr size_t kFaceViews = 10;    // five perspective faces per fisheye lens

// One extracted view folder, as the track knows it: which frames are on disk
// and the pixel size the intrinsics are built from.
struct ViewFolder {
    std::string dir;
    std::vector<std::string> stems;  // frame stems, sorted
    int width = 0, height = 0;
};

bool is_jpeg_name(const std::string& name) {
    auto ends = [&](const std::string& text, const char* suffix) {
        const std::size_t n = std::strlen(suffix);
        return text.size() >= n && text.compare(text.size() - n, n, suffix) == 0;
    };
    std::string low = name;
    for (char& c : low) c = (char)std::tolower((unsigned char)c);
    return ends(low, ".jpg") || ends(low, ".jpeg");
}

// Width and height out of the SOF marker: baseline or progressive, both of
// which extraction writes. A minimal JPEG-only probe, so this file never
// drags in a decoder (FrameMask.cpp's is behind the SAM build).
bool jpeg_size(const std::string& path, int& width, int& height) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    uint8_t head[2];
    bool ok = std::fread(head, 1, 2, f) == 2 && head[0] == 0xFF && head[1] == 0xD8;
    width = height = 0;
    while (ok) {
        uint8_t a = 0, marker = 0;
        ok = std::fread(&a, 1, 1, f) == 1 && a == 0xFF && std::fread(&marker, 1, 1, f) == 1;
        if (!ok) break;
        if (marker == 0xD8 || (marker >= 0xD0 && marker <= 0xD7)) continue;  // no length
        if (marker == 0xD9) break;                                          // EOI
        uint8_t len[2];
        if (std::fread(len, 1, 2, f) != 2) { ok = false; break; }
        const int bytes = (len[0] << 8) + len[1] - 2;
        const bool sof = marker >= 0xC0 && marker <= 0xCF &&
                         marker != 0xC4 && marker != 0xC8 && marker != 0xCC;
        if (sof) {
            uint8_t frame[5];
            if (bytes < 5 || std::fread(frame, 1, 5, f) != 5) { ok = false; break; }
            height = (frame[1] << 8) + frame[2];
            width = (frame[3] << 8) + frame[4];
            break;
        }
        if (bytes > 0 && std::fseek(f, bytes, SEEK_CUR) != 0) ok = false;
    }
    std::fclose(f);
    return ok && width > 0 && height > 0;
}

std::vector<ViewFolder> open_folders(const std::string& images_dir, size_t views,
                                     std::string& error) {
    std::vector<ViewFolder> out(views);
    for (size_t k = 0; k < views; k++) {
        ViewFolder& fo = out[k];
        fo.dir = images_dir + "/cam" + std::to_string(k);
        std::error_code ec;
        if (!fs::is_directory(fo.dir, ec)) {
            error = "no view folder " + fo.dir + " to build the model from";
            return {};
        }
        for (const fs::directory_entry& e : fs::directory_iterator(fo.dir, ec)) {
            if (ec || !e.is_regular_file()) continue;
            const std::string name = e.path().filename().string();
            if (is_jpeg_name(name)) fo.stems.push_back(e.path().stem().string());
        }
        std::sort(fo.stems.begin(), fo.stems.end());
        for (const std::string& stem : fo.stems) {
            int w = 0, h = 0;
            if (jpeg_size(fo.dir + "/" + stem + ".jpg", w, h) ||
                jpeg_size(fo.dir + "/" + stem + ".jpeg", w, h)) {
                fo.width = w;
                fo.height = h;
                break;
            }
        }
        if (fo.width <= 0) {
            error = "no readable JPEG in " + fo.dir + " to take the view's size from";
            return {};
        }
    }
    return out;
}

// The sidecar write_track_points_ply wrote: properties exactly x y z red
// green blue chunk, one float/uchar/int each.
struct PointRecord {
    float x, y, z;
    uint8_t red, green, blue;
    int32_t chunk;
};

bool read_track_points_ply(const std::string& path, size_t chunks,
                           std::vector<std::vector<Vec3>>& out, std::string& error) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) {
        error = "the file is not there";
        return false;
    }
    char line[256];
    auto next = [&] { return std::fgets(line, sizeof line, f) != nullptr; };
    if (!next() || std::strncmp(line, "ply", 3) != 0 ||
        !next() || std::strstr(line, "binary_little_endian") == nullptr) {
        std::fclose(f);
        error = "not the binary PLY this build writes";
        return false;
    }
    long long count = -1;
    std::vector<std::string> props;
    while (next()) {
        std::string text = line;
        if (text.rfind("element vertex ", 0) == 0) count = std::atoll(text.c_str() + 15);
        if (text.rfind("property", 0) == 0) props.push_back(text);
        if (text.rfind("end_header", 0) == 0) break;
    }
    static const char* kProps[] = {"float x", "float y", "float z", "uchar red",
                                   "uchar green", "uchar blue", "int chunk"};
    bool ours = props.size() == 7;
    for (size_t i = 0; ours && i < props.size(); i++)  // this build's order
        ours = props[i].find(kProps[i]) != std::string::npos;
    if (count < 0 || !ours) {
        std::fclose(f);
        error = "not the point layout this build writes";
        return false;
    }
    std::vector<PointRecord> recs((size_t)count);
    if (count > 0) {
        const size_t got = std::fread(recs.data(), sizeof(PointRecord), (size_t)count, f);
        if (got != (size_t)count) {
            std::fclose(f);
            error = "truncated: wanted " + std::to_string(count) + " records of " +
                    std::to_string(sizeof(PointRecord)) + " bytes, got " +
                    std::to_string(got);
            return false;
        }
    }
    std::fclose(f);
    out.assign(chunks, {});
    for (const PointRecord& r : recs) {
        if (r.chunk < 0 || (size_t)r.chunk >= chunks) continue;
        out[(size_t)r.chunk].push_back({r.x, r.y, r.z});
    }
    error.clear();
    return true;
}

}  // namespace

bool write_track_points_ply(const std::string& path, const sfm::slam::Trajectory& tr,
                            const std::vector<std::vector<Vec3>>& chunk_points) {
    size_t total = 0;
    for (const std::vector<Vec3>& c : chunk_points) total += c.size();
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    std::fprintf(f,
                 "ply\nformat binary_little_endian 1.0\nelement vertex %zu\n"
                 "property float x\nproperty float y\nproperty float z\n"
                 "property uchar red\nproperty uchar green\nproperty uchar blue\n"
                 "property int chunk\nend_header\n",
                 total);
    bool ok = true;
    const size_t chunks = tr.chunks.size();
    for (size_t c = 0; c < chunk_points.size() && c < chunks; c++) {
        for (const Vec3& p : chunk_points[c]) {
            PointRecord r{(float)p.x, (float)p.y, (float)p.z, 150, 150, 150, (int32_t)c};
            ok = ok && std::fwrite(&r, sizeof r, 1, f) == 1;
        }
    }
    return std::fclose(f) == 0 && ok;
}

bool build_slam_reconstruction(const std::string& images_dir, const std::string& track_path,
                               const std::string& sparse_dir,
                               const std::function<void(const std::string&)>& log,
                               std::string& error) {
    error.clear();
    auto say = [&](const std::string& line) {
        if (log) log(line);
    };
    sfm::slam::Trajectory tr;
    if (!sfm::slam::readTrajectory(track_path, tr, error)) return false;
    if (tr.chunks.empty()) {
        error = track_path + " has no tracked chunk to build a model from";
        return false;
    }
    const size_t views = tr.lenses.size();
    if (views != kFisheyeViews && views != kFaceViews) {
        error = track_path + " has " + std::to_string(views) +
                " views; a track-only model is built for the 2 fisheye or 10 face layout";
        return false;
    }
    const bool fisheye = views == kFisheyeViews;

    std::vector<ViewFolder> folders = open_folders(images_dir, views, error);
    if (folders.empty()) return false;

    // The faces share one focal, the axial face's side over two, however wide
    // the tilted views were written (app/Pano360.cpp's pano360_views).
    const double focal = fisheye ? folders[0].width / kPi : folders[0].width * 0.5;
    std::vector<sfm::Camera> cameras(views);
    for (size_t k = 0; k < views; k++) {
        sfm::Camera& c = cameras[k];
        c.id = (uint32_t)(k + 1);
        c.width = folders[k].width;
        c.height = folders[k].height;
        c.model = fisheye ? sfm::CamModel::OpenCVFisheye : sfm::CamModel::Pinhole;
        c.fx = c.fy = fisheye ? (double)folders[k].width / kPi : focal;
        c.cx = c.width * 0.5;
        c.cy = c.height * 0.5;
    }

    std::vector<std::vector<Vec3>> chunk_points;
    const std::string sidecar = track_path + ".points.ply";
    std::string ply_error;
    if (!read_track_points_ply(sidecar, tr.chunks.size(), chunk_points, ply_error))
        say("no map points read from " + sidecar + " (" + ply_error +
            "); the model trains from a random seed");

    std::vector<sfm::Reconstruction> models(tr.chunks.size());
    size_t skipped = 0;
    try {
        for (size_t c = 0; c < tr.chunks.size(); c++) {
            sfm::Reconstruction& m = models[c];
            for (size_t k = 0; k < views; k++) m.cameras[cameras[k].id] = cameras[k];
            uint32_t image_id = 1;
            uint64_t point_id = 1;
            std::set<int64_t> posed;
            for (const sfm::slam::TrackedFrame& fr : tr.frames) {
                if (fr.chunk != (int)c) continue;
                if (fr.status != sfm::slam::FrameStatus::Tracked) continue;
                posed.insert(fr.index);
                char stem[16];
                std::snprintf(stem, sizeof stem, "%05lld", (long long)fr.index);
                for (size_t k = 0; k < views; k++) {
                    const ViewFolder& fo = folders[k];
                    const auto found = std::lower_bound(fo.stems.begin(), fo.stems.end(), stem);
                    if (found == fo.stems.end() || *found != stem) continue;
                    sfm::Image im;
                    im.id = image_id++;
                    im.camera_id = cameras[k].id;
                    im.name = "cam" + std::to_string(k) + "/" + stem + ".jpg";
                    im.registered = true;
                    // sfm/map/TrackPriors.h's arithmetic: the view's rotation
                    // in the sphere frame carries the rig's, and the view's
                    // offset on it is metres only where the chunk is.
                    im.pose.R = mul(transpose(tr.lenses[k].R), fr.R);
                    const Vec3 offset = tr.chunks[c].metric
                                            ? mul(transpose(fr.R), tr.lenses[k].t)
                                            : Vec3{0, 0, 0};
                    const Vec3 centre = fr.c + offset;
                    im.pose.t = mul(im.pose.R, centre) * -1.0;
                    m.images[im.id] = im;
                }
            }
            for (const ViewFolder& fo : folders)
                for (const std::string& stem : fo.stems) {
                    const int64_t index = std::atoll(stem.c_str());
                    if (!posed.count(index)) skipped++;
                }
            if (c < chunk_points.size()) {
                sfm::Point3D p;
                p.rgb[0] = p.rgb[1] = p.rgb[2] = 150;
                for (const Vec3& xyz : chunk_points[c]) {
                    p.xyz = xyz;
                    m.points3D[point_id] = p;
                    point_id++;
                }
                m.next_point3D_id = point_id;
            }
            say("chunk " + std::to_string(c) + ": " + std::to_string(m.numRegistered()) +
                " posed views from the track, " + std::to_string(m.points3D.size()) +
                " map points");
        }
    } catch (const std::exception& e) {
        error = std::string("the track-only model could not be built: ") + e.what();
        return false;
    }
    if (skipped > 0)
        say(std::to_string(skipped) +
            " extracted views have no posed frame in the track and were left out");
    size_t posed = 0;
    for (const sfm::Reconstruction& m : models)
        posed = std::max(posed, (size_t)m.numRegistered());
    if (posed == 0) {
        error = "no frame of the track has an extracted view under " + images_dir;
        return false;
    }
    try {
        sfm::writeModels(models, fs::path(sparse_dir), false, {});
    } catch (const std::exception& e) {
        error = std::string("the track-only model could not be written: ") + e.what();
        return false;
    }
    say("wrote " + std::to_string(models.size()) + " track-only model(s) to " + sparse_dir);
    return true;
}

}  // namespace app
