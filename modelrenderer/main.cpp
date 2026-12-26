// folio-model-renderer — draws 3D models for Folio's preview (src/modelview.cpp).
//
// Started with the number of an inherited memory file. Each line on stdin asks
// for one picture:
//
//   WIDTH HEIGHT RED GREEN BLUE TURN TILT DISTANCE PANX PANY PANZ PATH
//
// with the background from 0 to 1, the rest as in orbit.h, and the path
// percent-encoded. The answer, once the pixels (RGBX, top row first) are in
// the memory file, is a line on stdout: "ok", or "failed" for a file that
// can't be read. It ends when stdin does, or Folio.

#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <iostream>
#include <optional>
#include <string>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <unistd.h>

#include <QByteArray>
#include <QByteArrayList>

#include <f3d/camera.h>
#include <f3d/engine.h>
#include <f3d/image.h>
#include <f3d/log.h>
#include <f3d/options.h>
#include <f3d/scene.h>
#include <f3d/window.h>

#include "orbit.h"

namespace {

struct Job {
    int width = 0;
    int height = 0;
    f3d::color_t background{0, 0, 0};
    Orbit orbit;
    QByteArray path;
};

std::optional<Job> parse(const QByteArray &line) {
    const QByteArrayList parts = line.split(' ');
    if (parts.size() != 12)
        return {};
    double n[11];
    for (int i = 0; i < 11; ++i) {
        bool ok = false;
        n[i] = parts[i].toDouble(&ok);
        if (!ok || !std::isfinite(n[i]))
            return {};
    }
    Job job;
    job.width = int(n[0]);
    job.height = int(n[1]);
    job.background = f3d::color_t{n[2], n[3], n[4]};
    job.orbit.turn = n[5];
    job.orbit.tilt = n[6];
    job.orbit.distance = n[7];
    job.orbit.pan = {n[8], n[9], n[10]};
    job.path = QByteArray::fromPercentEncoding(parts[11]);
    if (job.width < 1 || job.height < 1 || job.width > 16384 || job.height > 16384)
        return {};
    return job;
}

class Drawer {
public:
    explicit Drawer(int memory) : m_memory(memory) {}

    bool draw(const Job &job) {
        if (!m_engine)
            start();
        f3d::window &window = m_engine->getWindow();
        if (job.path != m_path)
            load(job.path);
        if (!m_loaded)
            return false;

        f3d::camera &camera = window.getCamera();
        if (!m_fitted || job.width != m_width || job.height != m_height) {
            m_width = job.width;
            m_height = job.height;
            window.setSize(m_width, m_height);
            // Fitted from where the model is first seen, so turning it
            // doesn't also move it nearer and further.
            const Orbit::Vector from = Orbit::toWorld(Orbit().towardsCamera(), m_yUp);
            camera.setState({{from[0], from[1], from[2]}, {0, 0, 0}, up(), Orbit::kViewAngle});
            camera.resetToBounds(0.9);
            m_middle = camera.getFocalPoint();
            const f3d::point3_t eye = camera.getPosition();
            m_distance = std::hypot(eye[0] - m_middle[0], eye[1] - m_middle[1], eye[2] - m_middle[2]);
            m_fitted = true;
        }

        m_engine->getOptions().render.background.color = job.background;
        const Orbit::Vector pan = Orbit::toWorld(job.orbit.pan, m_yUp);
        const Orbit::Vector from = Orbit::toWorld(job.orbit.towardsCamera(), m_yUp);
        f3d::camera_state_t state;
        for (int i = 0; i < 3; ++i) {
            state.focalPoint[i] = m_middle[i] + pan[i] * m_distance;
            state.position[i] = state.focalPoint[i] + from[i] * m_distance * job.orbit.distance;
        }
        state.viewUp = up();
        state.viewAngle = Orbit::kViewAngle;
        camera.setState(state);
        return share(window.renderToImage());
    }

private:
    f3d::vector3_t up() const { return m_yUp ? f3d::vector3_t{0, 1, 0} : f3d::vector3_t{0, 0, 1}; }

    void start() {
        f3d::engine::autoloadPlugins();
        // STEP and IGES, then 3MF; without one, the rest still show.
        for (const char *plugin : {"occt", "assimp"}) {
            try {
                f3d::engine::loadPlugin(plugin);
            } catch (const std::exception &) {
            }
        }
        m_engine.emplace(f3d::engine::createEGL());
    }

    void load(const QByteArray &path) {
        m_path = path;
        m_loaded = false;
        m_fitted = false;
        const QByteArray extension = path.mid(path.lastIndexOf('.') + 1).toLower();
        const bool cad = extension == "step" || extension == "stp" || extension == "iges" || extension == "igs";
        const bool stl = extension == "stl";
        // CAD and printing formats have z up, the others y.
        m_yUp = !cad && !stl && extension != "3mf";
        f3d::options &options = m_engine->getOptions();
        options.scene.up_direction = m_yUp ? f3d::direction_t{0, 1, 0} : f3d::direction_t{0, 0, 1};
        options.ui.loader_progress = false;
        options.render.effect.antialiasing.mode = "ssaa";
        options.render.light.intensity = 1.4;
        // An STL has no colors of its own.
        options.model.color.rgb.reset();
        if (stl)
            options.model.color.rgb = f3d::color_t{0.9, 0.9, 0.9};
        // A CAD file's parts are colored face by face.
        options.model.coloring = cad ? "direct" : "material";
        options.model.scivis.field = cad ? "cells" : "any";
        f3d::scene &scene = m_engine->getScene();
        scene.clear();
        try {
            scene.add(std::filesystem::path(path.toStdString()));
            m_loaded = true;
        } catch (const std::exception &) {
        }
    }

    bool share(const f3d::image &image) {
        const size_t width = image.getWidth(), height = image.getHeight(), channels = image.getChannelCount();
        if (width != size_t(m_width) || height != size_t(m_height) || (channels != 3 && channels != 4))
            return false;
        const size_t bytes = width * height * 4;
        if (bytes > m_mapped) {
            if (m_pixels)
                ::munmap(m_pixels, m_mapped);
            m_pixels = nullptr;
            m_mapped = 0;
            if (::ftruncate(m_memory, off_t(bytes)) != 0)
                return false;
            void *at = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, m_memory, 0);
            if (at == MAP_FAILED)
                return false;
            m_pixels = static_cast<unsigned char *>(at);
            m_mapped = bytes;
        }
        // F3D's rows come bottom first.
        const auto *from = static_cast<const unsigned char *>(image.getContent());
        for (size_t y = 0; y < height; ++y) {
            const unsigned char *in = from + (height - 1 - y) * width * channels;
            unsigned char *out = m_pixels + y * width * 4;
            if (channels == 4) {
                std::memcpy(out, in, width * 4);
                continue;
            }
            for (size_t x = 0; x < width; ++x, in += 3, out += 4) {
                std::memcpy(out, in, 3);
                out[3] = 255;
            }
        }
        return true;
    }

    int m_memory;
    unsigned char *m_pixels = nullptr;
    size_t m_mapped = 0;
    std::optional<f3d::engine> m_engine;
    QByteArray m_path;
    int m_width = 0;
    int m_height = 0;
    f3d::point3_t m_middle{0, 0, 0};
    double m_distance = 1;
    bool m_loaded = false;
    bool m_fitted = false;
    bool m_yUp = false;
};

} // namespace

int main(int argc, char *argv[]) {
    if (argc != 2) {
        std::fprintf(stderr, "folio-model-renderer: started by Folio's preview, not by hand\n");
        return 1;
    }
    // A big file takes a while to read; not after Folio has gone.
    ::prctl(PR_SET_PDEATHSIG, SIGKILL);
    // The answers alone go to stdout; what the libraries print there goes
    // to stderr instead.
    std::FILE *answers = ::fdopen(::dup(STDOUT_FILENO), "w");
    if (!answers || ::dup2(STDERR_FILENO, STDOUT_FILENO) < 0)
        return 1;
    f3d::log::setVerboseLevel(f3d::log::VerboseLevel::QUIET, true);

    Drawer drawer(std::atoi(argv[1]));
    std::string line;
    while (std::getline(std::cin, line)) {
        bool drawn = false;
        try {
            const std::optional<Job> job = parse(QByteArray::fromStdString(line));
            drawn = job && drawer.draw(*job);
        } catch (const std::exception &e) {
            std::fprintf(stderr, "folio-model-renderer: %s\n", e.what());
        }
        std::fputs(drawn ? "ok\n" : "failed\n", answers);
        std::fflush(answers);
    }
    return 0;
}
