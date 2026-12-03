// track_recon_test -- a reconstruction built from a SLAM track alone, both
// view layouts, read back through the trainer's own COLMAP readers
// (data/DatasetParser.h), plus the layouts it must refuse.

#include "app/TrackRecon.h"

#include "data/DatasetParser.h"
#include "sfm/core/Pose.h"
#include "sfm/slam/Trajectory.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

int g_failures = 0;

void expect(bool ok, const std::string& what) {
    std::printf("%s  %s\n", ok ? "ok  " : "BAD ", what.c_str());
    std::fflush(stdout);
    if (!ok) g_failures++;
}

constexpr double kPi = 3.14159265358979323846;

// A minimal baseline JPEG: a DQT, an SOF0 carrying the size, a one-symbol
// DHT and an SOS with two entropy bytes. Nothing decodes it; TrackRecon's
// probe and any curious human do.
std::vector<uint8_t> make_jpeg(int width, int height) {
    std::vector<uint8_t> out{0xFF, 0xD8};
    auto marker = [&](uint8_t id, const std::vector<uint8_t>& payload) {
        out.push_back(0xFF);
        out.push_back(id);
        const int len = (int)payload.size() + 2;
        out.push_back((uint8_t)(len >> 8));
        out.push_back((uint8_t)(len & 0xFF));
        out.insert(out.end(), payload.begin(), payload.end());
    };
    std::vector<uint8_t> dqt{0x00};
    dqt.insert(dqt.end(), 64, 0x10);
    marker(0xDB, dqt);
    marker(0xC0, {(uint8_t)8, (uint8_t)(height >> 8), (uint8_t)(height & 0xFF),
                  (uint8_t)(width >> 8), (uint8_t)(width & 0xFF), 0x01, 0x01, 0x11, 0x00});
    std::vector<uint8_t> dht(18, 0);
    dht[0] = 0x00;
    dht[1] = 0x01;  // one code, of length one, for symbol 0
    dht[17] = 0x00;
    marker(0xC4, dht);
    marker(0xDA, {0x01, 0x01, 0x00, 0x00, 0x3F, 0x00});
    out.push_back(0x3C);
    out.push_back(0x3C);
    out.push_back(0xFF);
    out.push_back(0xD9);
    return out;
}

bool write_jpeg(const fs::path& path, int width, int height) {
    const std::vector<uint8_t> bytes = make_jpeg(width, height);
    FILE* f = std::fopen(path.string().c_str(), "wb");
    if (!f) return false;
    const bool ok = std::fwrite(bytes.data(), 1, bytes.size(), f) == bytes.size();
    return std::fclose(f) == 0 && ok;
}

// Eight posed frames on a circle of radius three, one chunk, metric, t=0 --
// the view's rotation in the sphere frame is left at identity, so a view's
// camera is where the rig is and looks where it looks.
sfm::slam::Trajectory circle_track(size_t views) {
    sfm::slam::Trajectory tr;
    tr.fps = 30.0;
    tr.chunks.push_back({});
    tr.chunks[0].metric = true;
    tr.chunks[0].first = 0;
    tr.chunks[0].last = 7;
    tr.lenses.assign(views, {});
    for (int i = 0; i < 8; i++) {
        sfm::slam::TrackedFrame fr;
        fr.index = i * 10;
        fr.chunk = 0;
        fr.status = sfm::slam::FrameStatus::Tracked;
        fr.R = sfm::angleAxisToRotation({0, i * kPi / 4.0, 0});
        fr.c = {3.0 * std::sin(i * kPi / 4.0), 0.0, 3.0 * std::cos(i * kPi / 4.0)};
        fr.tracked = 10;
        tr.frames.push_back(fr);
    }
    return tr;
}

bool plant_jpegs(const std::string& images_dir, size_t views,
                 const std::vector<std::pair<int, int>>& sizes) {
    for (size_t k = 0; k < views; k++) {
        const fs::path dir = fs::path(images_dir) / ("cam" + std::to_string(k));
        std::error_code ec;
        fs::create_directories(dir, ec);
        const int w = k < sizes.size() ? sizes[k].first : sizes[0].first;
        const int h = k < sizes.size() ? sizes[k].second : sizes[0].second;
        for (int i = 0; i < 8; i++) {
            char stem[16];
            std::snprintf(stem, sizeof stem, "%05d.jpg", i * 10);
            if (!write_jpeg(dir / stem, w, h)) return false;
        }
    }
    return true;
}

double camera_centre_error(const ColmapImage& im, const sfm::Vec3& centre) {
    const sfm::Mat3 R = sfm::quaternionToRotation(
        {im.qvec[0], im.qvec[1], im.qvec[2], im.qvec[3]});
    const sfm::Vec3 t{im.tvec[0], im.tvec[1], im.tvec[2]};
    const sfm::Vec3 back = sfm::mul(sfm::transpose(R), t) * -1.0;
    return (back - centre).norm();
}

void run_fisheye(const fs::path& root) {
    const std::string images = (root / "images").string();
    sfm::slam::Trajectory tr = circle_track(2);
    fs::create_directories(root);
    const std::string track_path = (root / "sphere.track").string();
    expect(sfm::slam::writeTrajectory(track_path, tr), "the fisheye track is written");
    std::vector<std::vector<sfm::Vec3>> chunk_points(1);
    for (int i = 0; i < 5; i++) chunk_points[0].push_back({i * 0.5, 1.0 + i, 2.0 - i});
    expect(app::write_track_points_ply(track_path + ".points.ply", tr, chunk_points),
           "the sidecar points are written");
    expect(plant_jpegs(images, 2, {{64, 64}, {64, 64}}), "the fisheye views are planted");

    std::vector<std::string> lines;
    std::string error;
    const bool ok = app::build_slam_reconstruction(
        images, track_path, (root / "sparse").string(),
        [&](const std::string& l) { lines.push_back(l); }, error);
    expect(ok && error.empty(), "the fisheye build succeeds" +
                                     std::string(ok ? "" : ": " + error));

    const std::string model = (root / "sparse" / "0").string();
    const std::map<int32_t, ColmapCamera> cameras = read_cameras_binary(model);
    expect(cameras.size() == 2, "two fisheye cameras");
    const double focal = 64.0 / kPi;
    for (const auto& [id, cam] : cameras) {
        expect(cam.model == "OPENCV_FISHEYE" && cam.width == 64 && cam.height == 64,
               "camera " + std::to_string(id) + " is a 64x64 OPENCV_FISHEYE");
        expect(cam.params.size() == 8 && std::fabs(cam.params[0] - focal) < 1e-9 &&
                   std::fabs(cam.params[1] - focal) < 1e-9 &&
                   std::fabs(cam.params[2] - 32.0) < 1e-9 &&
                   std::fabs(cam.params[3] - 32.0) < 1e-9,
               "camera " + std::to_string(id) + " has f = side/pi and a centred principal point");
    }
    const std::map<int32_t, ColmapImage> images_read = read_images_binary(model);
    expect(images_read.size() == 16, "eight frames in two folders are all posed");
    bool names_ok = true, ids_ok = true, centres_ok = true;
    int32_t id = 1;
    for (const auto& kv : images_read) {
        const ColmapImage& im = kv.second;
        const int frame = std::atoi(im.name.c_str() + 5);
        ids_ok = ids_ok && im.camera_id == (int32_t)(1 + (id - 1) % 2);
        const int k = (int)((id - 1) % 2);
        char want[32];
        std::snprintf(want, sizeof want, "cam%d/%05d.jpg", k, frame);
        names_ok = names_ok && im.name == want;
        const sfm::slam::TrackedFrame* fr = tr.at(frame);
        centres_ok = centres_ok && fr && camera_centre_error(im, fr->c) < 1e-4;
        id++;
    }
    expect(names_ok, "the image names are camK/xxxxx.jpg in folder order");
    expect(ids_ok, "the image ids run camera by camera");
    expect(centres_ok, "the camera centres are the tracked positions");

    const ColmapPoints3D points = read_points3D_binary(model);
    expect(points.num() == 5, "the sidecar's five points are the model's seed (got " +
                                  std::to_string(points.num()) + ")");
    for (const std::string& l : lines) std::printf("    log: %s\n", l.c_str());
    bool coords_ok = points.num() == 5;
    for (int i = 0; coords_ok && i < 5; i++) {
        const sfm::Vec3 p{points.xyz[(size_t)i * 3], points.xyz[(size_t)i * 3 + 1],
                          points.xyz[(size_t)i * 3 + 2]};
        coords_ok = (p - chunk_points[0][(size_t)i]).norm() < 1e-5;
    }
    expect(coords_ok, "the points kept their chunk coordinates");
}

void run_faces(const fs::path& root) {
    fs::create_directories(root);
    const std::string images = (root / "images").string();
    sfm::slam::Trajectory tr = circle_track(10);
    const std::string track_path = (root / "faces.track").string();
    expect(sfm::slam::writeTrajectory(track_path, tr), "the faces track is written");
    // cam0 is the axial face the shared focal comes from; two of the tilted
    // views are half-height, at a size the focal must ignore.
    std::vector<std::pair<int, int>> sizes;
    for (size_t k = 0; k < 10; k++)
        sizes.push_back(k == 1 ? std::make_pair(96, 48)
                               : k == 2 ? std::make_pair(48, 96) : std::make_pair(48, 48));
    expect(plant_jpegs(images, 10, sizes), "the ten views are planted");
    std::string error;
    const bool ok = app::build_slam_reconstruction(
        images, track_path, (root / "sparse").string(), {}, error);
    expect(ok && error.empty(), "the faces build succeeds" +
                                     std::string(ok ? "" : ": " + error));

    const std::string model = (root / "sparse" / "0").string();
    const std::map<int32_t, ColmapCamera> cameras = read_cameras_binary(model);
    expect(cameras.size() == 10, "one camera per face folder");
    bool pinhole = true, focal_shared = true, centred = true;
    for (const auto& kv : cameras) {
        const ColmapCamera& cam = kv.second;
        pinhole = pinhole && cam.model == "PINHOLE";
        focal_shared = focal_shared && cam.params.size() == 4 &&
                       std::fabs(cam.params[0] - 24.0) < 1e-9 &&
                       std::fabs(cam.params[1] - 24.0) < 1e-9;
        centred = centred && std::fabs(cam.params[2] - cam.width * 0.5) < 1e-9 &&
                 std::fabs(cam.params[3] - cam.height * 0.5) < 1e-9;
    }
    expect(pinhole, "every face camera is PINHOLE");
    expect(focal_shared, "every face camera shares the axial face's focal, 24");
    expect(centred, "every principal point is its view's centre");

    const std::map<int32_t, ColmapImage> images_read = read_images_binary(model);
    expect(images_read.size() == 80, "eight frames in ten folders are all posed");
    const ColmapPoints3D points = read_points3D_binary(model);
    expect(points.num() == 0, "no sidecar, no 3D seed");
}

void run_refusals(const fs::path& root) {
    fs::create_directories(root);
    sfm::slam::Trajectory tr = circle_track(3);  // corners mode, not yet
    const std::string track_path = (root / "corners.track").string();
    expect(sfm::slam::writeTrajectory(track_path, tr), "the corners track is written");
    std::string error;
    expect(!app::build_slam_reconstruction((root / "images").string(), track_path,
                                           (root / "sparse").string(), {}, error),
           "a three-view layout is refused");
    expect(error.find("views") != std::string::npos, "...saying why");
    expect(!app::build_slam_reconstruction((root / "nothing").string(),
                                           (root / "missing.track").string(),
                                           (root / "sparse").string(), {}, error),
           "a missing track is refused");
}

}  // namespace

int main() {
    const fs::path root = fs::temp_directory_path() / "spirula_track_recon_test";
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root, ec);
    run_fisheye(root / "fisheye");
    run_faces(root / "faces");
    run_refusals(root / "refusals");
    if (!g_failures) fs::remove_all(root, ec);
    std::printf("%s\n", g_failures ? "FAILED" : "all passed");
    return g_failures ? 1 : 0;
    return g_failures ? 1 : 0;
}
