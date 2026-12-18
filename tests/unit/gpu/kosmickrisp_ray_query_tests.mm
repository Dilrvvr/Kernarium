// SPDX-License-Identifier: GPL-2.0-or-later

// Ray queries of the host Vulkan driver, through the Vulkan interface alone,
// with Metal's validation layer on.
//
// "on", which is also what no argument means, sets the switch that is off by
// default and traces a scene of bottom- and top-level structures from a
// compute shader that holds two ray queries at once: each thread shoots one
// ray along +z at a grid of points, takes the traversal's decisions the way
// the shader's mode says, and writes every value a query can report. The host
// compares each point of the grid with what the scene holds, for several
// ray flags, cull masks and ranges. When UML_RAY_QUERY_PICTURE names a file,
// the first scene is also written to it as a PPM picture.
//
// "off" is the same device without the switch: it must not advertise ray
// queries.
//
// A second argument names one scenario to run alone: touching_boxes,
// extreme_boxes, box_strides or aabb_opaque.
//
// The process exits with 77 when the GPU has no ray tracing hardware.

#include "kosmickrisp_ray_query_pipeline.hpp"

#import <Foundation/Foundation.h>

#include <cmath>
#include <initializer_list>
#include <limits>

namespace {

using namespace uml::gpu::test::rt;

// ---- What the scene holds ---------------------------------------------------

// Instances, with the masks and custom indices the scene gives them: a quad of
// two triangles at x in 0..1, the same quad at x in 2..3, the quad mirrored
// onto x in 4..5, and a box that fills 0..1 in x and z at y in 2..3.
struct Site {
    uint32_t custom;
    uint32_t mask;
    bool box;
    float x0, x1, y0, y1;
};
constexpr Site kScene[4] = {
    {10, 0x1, false, 0.0f, 1.0f, 0.0f, 1.0f},
    {11, 0x2, false, 2.0f, 3.0f, 0.0f, 1.0f},
    {12, 0x1, false, 4.0f, 5.0f, 0.0f, 1.0f},
    {13, 0x1, true, 0.0f, 1.0f, 2.0f, 3.0f},
};

struct Ray {
    uint32_t flags = 0;
    uint32_t mask = 0xff;
    Mode mode = kTake;
    float tmin = 0.0f;
    float tmax = 100.0f;
};

float point_x(uint32_t column) {
    return kMinX + (static_cast<float>(column) + 0.5f) * kStep;
}
float point_y(uint32_t row) {
    return kMinY + (static_cast<float>(row) + 0.5f) * kStep;
}

bool near(float a, float b, float tolerance = 2e-3f) {
    return std::fabs(a - b) <= tolerance;
}

std::string where(uint32_t column, uint32_t row, const char* what) {
    return std::string(what) + " at column " + std::to_string(column) + ", row " +
        std::to_string(row);
}

void require_vector(const float (&actual)[4], float x, float y, float z, const std::string& what) {
    require(near(actual[0], x) && near(actual[1], y) && near(actual[2], z), what);
}

// The columns of an instance's matrices: object to world is a translation
// (or a mirror in x with a translation), and world to object undoes it.
void check_matrices(const Hit& hit, int index, const std::string& what) {
    const bool mirror = index == 2;
    const float shift_x[4] = {0.0f, 2.0f, 5.0f, 0.0f};
    const float shift_y[4] = {0.0f, 0.0f, 0.0f, 2.0f};
    const float x_scale = mirror ? -1.0f : 1.0f;
    require_vector(hit.object_to_world[0], x_scale, 0, 0, what + ": object to world column 0");
    require_vector(hit.object_to_world[1], 0, 1, 0, what + ": object to world column 1");
    require_vector(hit.object_to_world[2], 0, 0, 1, what + ": object to world column 2");
    require_vector(hit.object_to_world[3], shift_x[index], shift_y[index], 0,
        what + ": object to world column 3");
    require_vector(hit.world_to_object[0], x_scale, 0, 0, what + ": world to object column 0");
    require_vector(hit.world_to_object[1], 0, 1, 0, what + ": world to object column 1");
    require_vector(hit.world_to_object[2], 0, 0, 1, what + ": world to object column 2");
    require_vector(hit.world_to_object[3], mirror ? shift_x[index] : -shift_x[index],
        -shift_y[index], 0, what + ": world to object column 3");
}

// Compares one thread's record with what the scene and the ray say.
void check_point(const Hit& hit, uint32_t column, uint32_t row, const Ray& ray) {
    const float x = point_x(column);
    const float y = point_y(row);
    const auto label = [&](const char* what) { return where(column, row, what); };

    require(hit.ray_flags == ray.flags, label("ray flags"));
    require(near(hit.tmin, ray.tmin), label("minimum distance"));
    require_vector(hit.world_origin, x, y, -1.0f, label("world ray origin"));
    require_vector(hit.world_direction, 0, 0, 1, label("world ray direction"));

    int covering = -1;
    for (int i = 0; i < 4; ++i) {
        if (x >= kScene[i].x0 && x <= kScene[i].x1 && y >= kScene[i].y0 && y <= kScene[i].y1)
            covering = i;
    }
    const bool visible = covering >= 0 && (kScene[covering].mask & ray.mask) != 0;
    const bool in_range = ray.tmin <= 1.0f && 1.0f <= ray.tmax; // the quads, at z = 0
    const bool box_reached = ray.tmin <= 2.0f && ray.tmax >= 1.0f; // the box, from z = 0 to 1
    const bool opaque_triangles = (ray.flags & kNoOpaque) == 0;
    const bool culled = (ray.flags & (kCullBack | kSkipTriangles)) != 0;
    const bool skipped_boxes = (ray.flags & kSkipBoxes) != 0;
    // Every geometry of the scene is opaque, so culling the opaque takes all
    // of it, and culling the non-opaque, forcing opacity and stopping at the
    // first hit change nothing the scene shows.
    const bool culled_opaque = (ray.flags & kCullOpaque) != 0;
    // A generated hit has to lie within the ray.
    const bool generated_in_range = ray.tmin <= kBoxHit && kBoxHit <= ray.tmax;

    // The second query sees every instance with no flags.
    const bool other_hits = covering >= 0 && !kScene[covering].box && in_range;
    require(hit.other_type == (other_hits ? 1u : 0u), label("what the second query found"));

    if (culled_opaque || !visible ||
        !(covering >= 0 && kScene[covering].box ? box_reached : in_range)) {
        require(hit.type == 0, label("a miss"));
        require(hit.candidates == 0, label("no candidates"));
        return;
    }

    const Site& placement = kScene[covering];
    if (placement.box && skipped_boxes) {
        require(hit.type == 0 && hit.candidates == 0, label("skipped boxes"));
        return;
    }
    if (placement.box) {
        // A box is always a candidate; it only counts once the shader says so.
        require(hit.candidates == 1, label("one candidate of a box"));
        require(hit.candidate_type == 1, label("the candidate is a box"));
        require(hit.candidate_custom == static_cast<int32_t>(placement.custom),
            label("the box's custom index"));
        if (ray.mode == kResolve && !generated_in_range) {
            // The generated distance is outside the ray: nothing is committed.
            require(hit.type == 0, label("a generated hit outside the ray"));
        } else if (ray.mode == kResolve) {
            require(hit.type == 2, label("a generated hit"));
            require(near(hit.t, kBoxHit), label("the generated distance"));
            require(
                hit.instance == covering && hit.custom == static_cast<int32_t>(placement.custom),
                label("the box's instance"));
            require(
                hit.geometry == 0 && hit.primitive == 0, label("the box's geometry and primitive"));
            require_vector(hit.object_origin, x, y - 2.0f, -1.0f, label("object ray origin"));
            require_vector(hit.object_direction, 0, 0, 1, label("object ray direction"));
            check_matrices(hit, covering, label("box"));
        } else {
            require(hit.type == 0, label("a box nobody committed"));
        }
        return;
    }

    const float xo = covering == 2 ? 5.0f - x : x - placement.x0;
    const float yo = y - placement.y0;
    const uint32_t primitive = xo + yo < 1.0f ? 0 : 1;
    const float u = primitive == 0 ? xo : 1.0f - yo;
    const float v = primitive == 0 ? yo : xo + yo - 1.0f;

    if (culled) {
        // Every triangle turns its back to the ray, so the flag that culls
        // back faces takes all of them, as does the one that skips triangles,
        // and the one that culls front faces takes none.
        require(hit.type == 0 && hit.candidates == 0, label("culled triangles"));
        return;
    }

    if (opaque_triangles) {
        // An opaque triangle commits itself and is never a candidate.
        require(hit.candidates == 0, label("an opaque triangle is no candidate"));
        require(hit.type == 1, label("a committed triangle"));
    } else {
        require(hit.candidates == 1, label("one candidate"));
        require(hit.candidate_type == 0, label("the candidate is a triangle"));
        require(near(hit.candidate_t, 1.0f), label("the candidate's distance"));
        require(hit.candidate_custom == static_cast<int32_t>(placement.custom),
            label("the candidate's custom index"));
        if (ray.mode == kStopAtFirst) {
            require(hit.type == 0, label("nothing committed once the query stopped"));
            return;
        }
        require(hit.type == (ray.mode == kResolve ? 1u : 0u), label("a confirmed triangle"));
        if (ray.mode != kResolve)
            return;
    }
    require(near(hit.t, 1.0f), label("distance"));
    require(hit.instance == covering && hit.custom == static_cast<int32_t>(placement.custom),
        label("instance"));
    require(hit.geometry == 0, label("geometry index"));
    require(hit.primitive == static_cast<int32_t>(primitive), label("primitive index"));
    require(near(hit.u, u) && near(hit.v, v), label("barycentrics"));
    // The quad's triangles go counter-clockwise in the xy plane and the ray
    // travels along +z, so the determinant of the watertight test is negative:
    // a back face, mirrored or not, because facing is decided in object space.
    require(hit.front == 0, label("back face"));
    require_vector(hit.object_origin, xo, yo, -1.0f, label("object ray origin"));
    require_vector(hit.object_direction, 0, 0, 1, label("object ray direction"));
    check_matrices(hit, covering, label("quad"));
}

void check_all(const std::vector<Hit>& hits, const Ray& ray) {
    for (uint32_t row = 0; row < kHeight; ++row) {
        for (uint32_t column = 0; column < kWidth; ++column)
            check_point(hits[row * kWidth + column], column, row, ray);
    }
}

// The scene as a picture: the colour of what each point of the grid hits.
void write_picture(const std::vector<Hit>& hits, const char* path) {
    std::FILE* file = std::fopen(path, "wb");
    require(file != nullptr, "the picture cannot be opened");
    constexpr uint32_t scale = 8;
    std::fprintf(file, "P6\n%u %u\n255\n", kWidth * scale, kHeight * scale);
    for (uint32_t row = kHeight; row-- > 0;) {
        for (uint32_t repeat = 0; repeat < scale; ++repeat) {
            for (uint32_t column = 0; column < kWidth; ++column) {
                const Hit& hit = hits[row * kWidth + column];
                float colour[3] = {0.05f, 0.07f + 0.1f * static_cast<float>(row) / kHeight, 0.2f};
                if (hit.type == 1) {
                    const float w = 1.0f - hit.u - hit.v;
                    const float base[3] = {hit.custom == 10 ? 0.9f : 0.2f,
                        hit.custom == 11 ? 0.9f : 0.3f, hit.custom == 12 ? 0.9f : 0.3f};
                    for (int c = 0; c < 3; ++c)
                        colour[c] = base[c] *
                            (0.55f +
                                0.45f *
                                    (c == 0 ? w
                                            : c == 1 ? hit.u
                                                     : hit.v));
                } else if (hit.type == 2) {
                    colour[0] = 1.0f;
                    colour[1] = 0.7f;
                    colour[2] = 0.1f;
                }
                uint8_t pixel[3];
                for (int c = 0; c < 3; ++c)
                    pixel[c] = static_cast<uint8_t>(
                        std::lround(std::fmin(std::fmax(colour[c], 0.0f), 1.0f) * 255.0f));
                for (uint32_t i = 0; i < scale; ++i)
                    std::fwrite(pixel, 1, 3, file);
            }
        }
    }
    std::fclose(file);
}

// ---- Boxes that touch -----------------------------------------------------------

// A ray that meets only a face, an edge or a corner of a box still touches it
// in Vulkan, where Metal's test takes a box as open: the driver makes every
// box a little larger on its way to Metal. The scene is a lattice of unit
// boxes that share their faces, stride 32 with garbage between them, and
// boxes that are not what they seem: a flat one, which a ray crosses in its
// plane, one whose minimum is above its maximum by a single step, and one
// with a NaN, both of which Vulkan takes as inactive and no ray may find. The
// grid of rays has a point at every half, so every ray that meets the
// lattice does so at the middle of a box, on a face, on an edge, or at a
// corner, and the candidates of each are those of the closed boxes.
struct PaddedBox {
    float bounds[6];
    uint32_t padding[2];
};
static_assert(sizeof(PaddedBox) == 32);

constexpr uint32_t kLatticeSide = 3;
constexpr float kFlatX = 8.0f;
constexpr float kInactiveX = 12.0f;
constexpr float kNanX = 14.0f;

std::vector<PaddedBox> touching_boxes(float shift) {
    std::vector<PaddedBox> boxes;
    const auto add = [&](std::initializer_list<float> bounds) {
        PaddedBox box{};
        std::copy(bounds.begin(), bounds.end(), box.bounds);
        box.padding[0] = box.padding[1] = 0x7FC0FFEEu;
        boxes.push_back(box);
    };
    for (uint32_t j = 0; j < kLatticeSide; ++j) {
        for (uint32_t i = 0; i < kLatticeSide; ++i) {
            const float x = static_cast<float>(i) + shift;
            add({x, static_cast<float>(j), 0.0f, x + 1.0f, static_cast<float>(j + 1), 1.0f});
        }
    }
    add({kFlatX + shift, 0.0f, 0.5f, kFlatX + 1.0f + shift, 1.0f, 0.5f});
    add({std::nextafter(kInactiveX + shift, 100.0f), 0.0f, 0.0f, kInactiveX + shift, 1.0f, 1.0f});
    add({std::nanf(""), 0.0f, 0.0f, kNanX + 1.0f + shift, 1.0f, 1.0f});
    return boxes;
}

// How many boxes the closed rays along z through (x, y) meet.
uint32_t touching_candidates(float x, float y, float shift) {
    uint32_t count = 0;
    for (uint32_t j = 0; j < kLatticeSide; ++j) {
        for (uint32_t i = 0; i < kLatticeSide; ++i) {
            const float x0 = static_cast<float>(i) + shift;
            if (x >= x0 && x <= x0 + 1.0f && y >= static_cast<float>(j) &&
                y <= static_cast<float>(j + 1))
                ++count;
        }
    }
    if (x >= kFlatX + shift && x <= kFlatX + 1.0f + shift && y >= 0.0f && y <= 1.0f)
        ++count;
    return count;
}

void check_touching_boxes(Device& d) {
    constexpr VkBufferUsageFlags input =
        VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR;
    constexpr VkBuildAccelerationStructureFlagsKHR flags =
        VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR |
        VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR;

    const auto boxes = touching_boxes(0.0f);
    Buffer data = make_host_buffer(d, boxes.data(), boxes.size() * sizeof(PaddedBox), input);
    Geometry bottom;
    bottom.flags = flags;
    bottom.add(aabbs(data.address, sizeof(PaddedBox)), range(static_cast<uint32_t>(boxes.size())));
    const auto bottom_sizes = build_sizes(d, bottom);
    As bottom_as = build_as(d, bottom);

    Buffer instance_buffer =
        make_buffer(d, sizeof(VkAccelerationStructureInstanceKHR), input, Placement::Host);
    const Instance list[1] = {{translation(0), 7, 0xff, 0, 0, bottom_as.address}};
    write_instances(instance_buffer, list);
    Geometry top = tlas_geometry(instance_buffer.address, 1, flags);
    const auto top_sizes = build_sizes(d, top);
    As top_as = build_as(d, top);

    Buffer hits = make_buffer(
        d, kWidth * kHeight * sizeof(Hit), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, Placement::Host);
    Pipeline pipeline = make_pipeline(d);
    bind_scene(d, pipeline, top_as, hits);

    const auto check = [&](float shift, const char* what) {
        Push push{};
        push.min_x = push.min_y = -0.25f;
        push.step_x = push.step_y = 0.5f;
        push.cull_mask = 0xff;
        push.mode = kTake;
        push.tmax = 100.0f;
        const auto result = trace(d, pipeline, hits, push);
        for (uint32_t row = 0; row < kHeight; ++row) {
            for (uint32_t column = 0; column < kWidth; ++column) {
                const Hit& hit = result[row * kWidth + column];
                const float x = 0.5f * static_cast<float>(column);
                const float y = 0.5f * static_cast<float>(row);
                const uint32_t expected = touching_candidates(x, y, shift);
                const std::string label = std::string(what) + ": " + where(column, row, "ray");
                require(
                    hit.candidates == expected, label + " has the candidates of the closed boxes");
                require(hit.type == 0, label + " commits nothing");
                if (expected > 0)
                    require(hit.candidate_type == 1 && hit.candidate_custom == 7,
                        label + " finds a box of the instance");
            }
        }
    };
    check(0.0f, "built");

    // The same boxes a step along, as an update: the structure that holds
    // them is built again, as Vulkan asks of what refers to an updated one.
    const auto moved = touching_boxes(1.0f);
    std::memcpy(data.mapped, moved.data(), moved.size() * sizeof(PaddedBox));
    Buffer update_scratch =
        make_scratch(d, std::max(bottom_sizes.updateScratchSize, bottom_sizes.buildScratchSize));
    submit(d, [&](VkCommandBuffer cmd) {
        record_build(d, cmd, bottom, bottom_as, update_scratch, &bottom_as);
    });
    Buffer top_scratch = make_scratch(d, top_sizes.buildScratchSize);
    submit(d, [&](VkCommandBuffer cmd) { record_build(d, cmd, top, top_as, top_scratch); });
    check(1.0f, "updated");

    destroy_buffer(d, top_scratch);
    destroy_buffer(d, update_scratch);
    destroy_pipeline(d, pipeline);
    destroy_buffer(d, hits);
    destroy_as(d, top_as);
    destroy_buffer(d, instance_buffer);
    destroy_as(d, bottom_as);
    destroy_buffer(d, data);
}

// ---- Boxes at the ends of the float range, and boxes any stride apart -------------

// A bottom-level structure of boxes read from `data` at `stride`, one instance
// of it, and the grid of rays at half steps (the first row at `first_y`)
// through it. Returns what each thread wrote.
std::vector<Hit> trace_boxes(Device& d, const void* data, size_t size, VkDeviceSize stride,
    uint32_t count, float first_y = -0.25f) {
    constexpr VkBufferUsageFlags input =
        VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR;
    Buffer buffer = make_host_buffer(d, data, size, input);
    Geometry bottom;
    bottom.add(aabbs(buffer.address, stride), range(count));
    As bottom_as = build_as(d, bottom);
    Buffer instance_buffer =
        make_buffer(d, sizeof(VkAccelerationStructureInstanceKHR), input, Placement::Host);
    const Instance list[1] = {{translation(0), 7, 0xff, 0, 0, bottom_as.address}};
    write_instances(instance_buffer, list);
    As top_as = build_as(d, tlas_geometry(instance_buffer.address, 1, 0));
    Buffer hits = make_buffer(
        d, kWidth * kHeight * sizeof(Hit), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, Placement::Host);
    Pipeline pipeline = make_pipeline(d);
    bind_scene(d, pipeline, top_as, hits);

    Push push{};
    push.min_x = -0.25f;
    push.min_y = first_y;
    push.step_x = push.step_y = 0.5f;
    push.cull_mask = 0xff;
    push.mode = kTake;
    push.tmax = 100.0f;
    auto result = trace(d, pipeline, hits, push);

    destroy_pipeline(d, pipeline);
    destroy_buffer(d, hits);
    destroy_as(d, top_as);
    destroy_buffer(d, instance_buffer);
    destroy_as(d, bottom_as);
    destroy_buffer(d, buffer);
    return result;
}

// Whether the closed box meets the ray along +z from z = -1 at (x, y), for a
// ray that reaches z = 99: a box that is inactive, with a NaN or a minimum
// above its maximum, meets none.
bool meets(const float (&box)[6], float x, float y) {
    for (const float value : box) {
        if (std::isnan(value))
            return false;
    }
    if (box[0] > box[3] || box[1] > box[4] || box[2] > box[5])
        return false;
    return x >= box[0] && x <= box[3] && y >= box[1] && y <= box[4] && box[5] >= -1.0f &&
        box[2] <= 99.0f;
}

// Compares each thread's candidates with the boxes the data holds `stride`
// apart, read as Vulkan reads them.
void check_candidates(const std::vector<Hit>& result, const unsigned char* data, size_t stride,
    uint32_t count, float first_y, const std::string& what) {
    for (uint32_t row = 0; row < kHeight; ++row) {
        for (uint32_t column = 0; column < kWidth; ++column) {
            const float x = 0.5f * static_cast<float>(column);
            const float y = first_y + 0.25f + 0.5f * static_cast<float>(row);
            uint32_t expected = 0;
            for (uint32_t i = 0; i < count; ++i) {
                float box[6];
                std::memcpy(box, data + stride * i, sizeof box);
                expected += meets(box, x, y) ? 1u : 0u;
            }
            const Hit& hit = result[row * kWidth + column];
            require(hit.candidates == expected,
                what + ": " + where(column, row, "ray") + " has " + std::to_string(hit.candidates) +
                    " candidates, not " + std::to_string(expected));
            require(hit.type == 0, what + ": boxes commit nothing");
        }
    }
}

// A box with a bound at the end of the float range is made larger without
// the bound overflowing, which Metal traces unreliably, and without a box that
// is long in one axis growing in the others.
void check_extreme_boxes(Device& d) {
    constexpr float kMax = std::numeric_limits<float>::max();
    struct Case {
        const char* what;
        float bounds[6];
        float first_y;
    };
    const Case cases[] = {
        {"a box as wide as the float range", {-kMax, 0.0f, 0.0f, kMax, 1.0f, 1.0f}, -0.25f},
        {"a box as large as the float range in x and y",
            {-kMax, -kMax, 0.0f, kMax, kMax, 1.0f}, -0.25f},
        {"a box as large as the float range in every axis",
            {-kMax, -kMax, -kMax, kMax, kMax, kMax}, -0.25f},
        {"a box a million long and a thousandth wide, missed",
            {0.0f, 0.0f, 0.0f, 1.0e6f, 1.0e-3f, 1.0f}, -0.25f},
        {"a box a million long and a thousandth wide, met",
            {0.0f, 0.0f, 0.0f, 1.0e6f, 1.0e-3f, 1.0f}, -0.2495f},
    };
    for (const Case& c : cases) {
        const auto result = trace_boxes(d, c.bounds, sizeof c.bounds, 24, 1, c.first_y);
        check_candidates(
            result, reinterpret_cast<const unsigned char*>(c.bounds), 24, 1, c.first_y, c.what);
    }
}

// Vulkan reads the boxes of a geometry `stride` bytes apart, which may be
// any multiple of 8: 0 reads one box for every primitive, and less than 24
// reads boxes that overlap.
void check_box_strides(Device& d) {
    const float data[24] = {0, 0, 0, 1, 1, 1, 2, 2, 2, 3, 3, 3, 4, 4, 4, 5, 5, 5, 6, 6, 6, 7, 7, 7};
    for (const size_t stride : {0, 8, 16, 24}) {
        const auto result = trace_boxes(d, data, sizeof data, stride, 3);
        check_candidates(result, reinterpret_cast<const unsigned char*>(data), stride, 3, -0.25f,
            "boxes " + std::to_string(stride) + " bytes apart");
    }
}

// A box that is a candidate is told whether it is opaque: what its geometry
// says, unless the instance forces the answer, and unless the ray's own flags
// do over both.
bool box_is_opaque(uint32_t ray_flags, uint32_t instance_flags, bool geometry_opaque) {
    if ((ray_flags & kOpaque) != 0)
        return true;
    if ((ray_flags & kNoOpaque) != 0)
        return false;
    if ((instance_flags & VK_GEOMETRY_INSTANCE_FORCE_OPAQUE_BIT_KHR) != 0)
        return true;
    if ((instance_flags & VK_GEOMETRY_INSTANCE_FORCE_NO_OPAQUE_BIT_KHR) != 0)
        return false;
    return geometry_opaque;
}

// Four boxes side by side, alternately opaque and not, in three instances
// that leave that to the geometry, force it opaque and force it not.
void check_aabb_opaque(Device& d) {
    constexpr VkBufferUsageFlags input =
        VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR;
    const float boxes[4][6] = {{0, 0, 0, 1, 1, 1}, {1, 0, 0, 2, 1, 1}, {2, 0, 0, 3, 1, 1},
        {3, 0, 0, 4, 1, 1}};
    Buffer data = make_host_buffer(d, boxes, sizeof boxes, input);
    Geometry bottom;
    for (uint32_t g = 0; g < 4; ++g) {
        auto geometry = aabbs(data.address + g * 24, 24);
        geometry.flags = (g & 1) != 0 ? 0 : VK_GEOMETRY_OPAQUE_BIT_KHR;
        bottom.add(geometry, range(1));
    }
    As bottom_as = build_as(d, bottom);

    constexpr uint32_t instance_flags[3] = {0, VK_GEOMETRY_INSTANCE_FORCE_OPAQUE_BIT_KHR,
        VK_GEOMETRY_INSTANCE_FORCE_NO_OPAQUE_BIT_KHR};
    Buffer instance_buffer =
        make_buffer(d, 3 * sizeof(VkAccelerationStructureInstanceKHR), input, Placement::Host);
    const Instance list[3] = {
        {translation(0, 0), 0, 0xff, 0, instance_flags[0], bottom_as.address},
        {translation(0, 2), 1, 0xff, 0, instance_flags[1], bottom_as.address},
        {translation(0, 4), 2, 0xff, 0, instance_flags[2], bottom_as.address}};
    write_instances(instance_buffer, list);
    As top_as = build_as(d, tlas_geometry(instance_buffer.address, 3, 0));

    Buffer hits = make_buffer(
        d, kWidth * kHeight * sizeof(Hit), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, Placement::Host);
    Pipeline pipeline = make_pipeline(d);
    bind_scene(d, pipeline, top_as, hits);

    for (const uint32_t ray_flags : {0u, kOpaque, kNoOpaque}) {
        Push push{};
        push.min_x = -0.25f;
        push.min_y = 0.0f;
        push.step_x = 0.5f;
        push.step_y = 1.0f;
        push.cull_mask = 0xff;
        push.mode = kTake;
        push.tmax = 100.0f;
        push.ray_flags = ray_flags;
        const auto result = trace(d, pipeline, hits, push);
        for (uint32_t instance = 0; instance < 3; ++instance) {
            for (uint32_t box = 0; box < 4; ++box) {
                const Hit& hit = result[2 * instance * kWidth + 2 * box + 1];
                const std::string label = "ray flags " + std::to_string(ray_flags) +
                    ", instance " + std::to_string(instance) + ", box " + std::to_string(box);
                require(hit.candidates == 1 && hit.candidate_type == 1 &&
                        hit.candidate_custom == static_cast<int32_t>(instance),
                    label + " finds the box");
                const bool expected = box_is_opaque(ray_flags, instance_flags[instance], box % 2 == 0);
                require(hit.candidate_opaque == (expected ? 1u : 0u),
                    label + " is told the box is " + (expected ? "opaque" : "not opaque"));
            }
        }
    }

    destroy_pipeline(d, pipeline);
    destroy_buffer(d, hits);
    destroy_as(d, top_as);
    destroy_buffer(d, instance_buffer);
    destroy_as(d, bottom_as);
    destroy_buffer(d, data);
}

// ---- The scenarios ------------------------------------------------------------

void check_off(Device& d) {
    const auto available = device_extensions(d);
    require(!has_extension(available, VK_KHR_RAY_QUERY_EXTENSION_NAME),
        "ray queries are advertised without the switch");
    auto features2 =
        structure<VkPhysicalDeviceFeatures2>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2);
    auto ray_query = structure<VkPhysicalDeviceRayQueryFeaturesKHR>(
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR);
    features2.pNext = &ray_query;
    instance_function<PFN_vkGetPhysicalDeviceFeatures2>(d.instance, "vkGetPhysicalDeviceFeatures2")(
        d.physical, &features2);
    require(ray_query.rayQuery == VK_FALSE, "the ray query feature is set without the switch");
}

void check_on(Device& d, const char* picture, const char* only) {
    const auto available = device_extensions(d);
    require(has_extension(available, VK_KHR_RAY_QUERY_EXTENSION_NAME),
        "the extension is not advertised");
    auto features2 =
        structure<VkPhysicalDeviceFeatures2>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2);
    auto ray_query = structure<VkPhysicalDeviceRayQueryFeaturesKHR>(
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR);
    features2.pNext = &ray_query;
    instance_function<PFN_vkGetPhysicalDeviceFeatures2>(d.instance, "vkGetPhysicalDeviceFeatures2")(
        d.physical, &features2);
    require(ray_query.rayQuery == VK_TRUE, "the ray query feature is not set");

    open_device(d, true, true);

    // One of the scenarios by itself, to run it alone.
    if (only != nullptr) {
        if (std::strcmp(only, "touching_boxes") == 0)
            check_touching_boxes(d);
        else if (std::strcmp(only, "extreme_boxes") == 0)
            check_extreme_boxes(d);
        else if (std::strcmp(only, "box_strides") == 0)
            check_box_strides(d);
        else if (std::strcmp(only, "aabb_opaque") == 0)
            check_aabb_opaque(d);
        else
            uml::testing::fail(std::string("no scenario named ") + only);
        check(d.DeviceWaitIdle(d.device), "vkDeviceWaitIdle");
        d.DestroyDevice(d.device, nullptr);
        return;
    }

    // The quad of two triangles from the acceleration structure test, and the
    // unit box.
    const float square[4][4] = {{0, 0, 0, 0}, {1, 0, 0, 0}, {0, 1, 0, 0}, {1, 1, 0, 0}};
    const uint32_t indices[6] = {0, 1, 2, 2, 1, 3};
    const float box[6] = {0, 0, 0, 1, 1, 1};
    constexpr VkBufferUsageFlags input =
        VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR;
    Buffer vertices = make_host_buffer(d, square, sizeof square, input);
    Buffer index_buffer = make_host_buffer(d, indices, sizeof indices, input);
    Buffer box_buffer = make_host_buffer(d, box, sizeof box, input);

    Geometry quad;
    quad.add(triangles(VK_FORMAT_R32G32B32_SFLOAT, vertices.address, 16, 3, VK_INDEX_TYPE_UINT32,
                 index_buffer.address),
        range(2));
    Geometry boxes;
    boxes.add(aabbs(box_buffer.address, 24), range(1));
    As quad_as = build_as(d, quad);
    As box_as = build_as(d, boxes);

    Buffer instance_buffer =
        make_buffer(d, 4 * sizeof(VkAccelerationStructureInstanceKHR), input, Placement::Host);
    const Instance list[4] = {
        {translation(0), 10, 0x1, 0, 0, quad_as.address},
        {translation(2), 11, 0x2, 0, 0, quad_as.address},
        {{{{-1, 0, 0, 5}, {0, 1, 0, 0}, {0, 0, 1, 0}}}, 12, 0x1, 0, 0, quad_as.address},
        {translation(0, 2), 13, 0x1, 0, 0, box_as.address},
    };
    write_instances(instance_buffer, list);
    Geometry top = tlas_geometry(
        instance_buffer.address, 4, VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR);
    As top_as = build_as(d, top);

    Buffer hits = make_buffer(
        d, kWidth * kHeight * sizeof(Hit), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, Placement::Host);
    Pipeline pipeline = make_pipeline(d);
    bind_scene(d, pipeline, top_as, hits);

    const auto push_of = [](const Ray& ray) {
        Push push{};
        push.ray_flags = ray.flags;
        push.cull_mask = ray.mask;
        push.mode = ray.mode;
        push.tmin = ray.tmin;
        push.tmax = ray.tmax;
        return push;
    };
    const auto run = [&](const Ray& ray) {
        const auto result = trace(d, pipeline, hits, push_of(ray));
        check_all(result, ray);
        return result;
    };

    // The scene as it is: opaque triangles commit, boxes are only candidates.
    run({});
    const auto resolved = run({.mode = kResolve}); // boxes become hits
    if (picture != nullptr)
        write_picture(resolved, picture);
    run({.flags = kNoOpaque, .mode = kTake});    // triangles are candidates nobody takes
    run({.flags = kNoOpaque, .mode = kResolve}); // ... and taken
    run({.flags = kNoOpaque, .mode = kStopAtFirst});
    run({.mask = 0x1, .mode = kResolve});        // the instance with mask 2 is invisible
    run({.mask = 0x2, .mode = kResolve});        // only that one
    run({.mask = 0x4, .mode = kResolve});        // none
    run({.flags = kCullBack, .mode = kResolve}); // every triangle shows its back
    run({.flags = kCullFront, .mode = kResolve});
    run({.flags = kSkipTriangles, .mode = kResolve}); // only the boxes
    run({.flags = kSkipBoxes, .mode = kResolve});     // only the triangles
    run({.mode = kResolve, .tmax = 0.5f});       // nothing within reach
    run({.mode = kResolve, .tmin = 1.2f});       // everything is nearer
    // Flags that change nothing in a scene of opaque geometry, and the one that
    // takes all of it.
    run({.flags = kOpaque, .mode = kResolve});
    run({.flags = kTerminateOnFirstHit, .mode = kResolve});
    run({.flags = kCullNoOpaque, .mode = kResolve});
    run({.flags = kCullOpaque, .mode = kResolve});
    // A ray that starts and ends at one distance still tests it: at 1.5 it is
    // inside the box, which it finds, and the hit generated at 1.5 is within
    // the ray; the triangles at 1 are not. A generated hit at the end of the
    // range counts as well. (The distance of a triangle hit is the hardware's,
    // so no ray ends exactly on one.)
    run({.mode = kResolve, .tmin = 1.5f, .tmax = 1.5f});
    run({.mode = kResolve, .tmin = 0.9f, .tmax = 1.5f});
    run({.mode = kResolve, .tmin = 0.9f, .tmax = 1.4f}); // a generated hit past the end is dropped
    run({.mode = kResolve, .tmin = 1.6f});               // ... and one before the start

    // The same scene through every other way to write the structure's
    // descriptor: a template that updates a set, and push descriptors, written
    // directly and through a template. A structure named by a descriptor of
    // eight bytes of a wrong kind finds nothing, so each must trace the scene.
    const Ray resolve{.mode = kResolve};
    const SceneData scene{top_as.handle, {hits.buffer, 0, VK_WHOLE_SIZE}};
    const auto run_pushed = [&](const Pipeline& p, auto&& push_descriptors) {
        std::memset(hits.mapped, 0xAA, hits.size);
        submit(d, [&](VkCommandBuffer cmd) {
            d.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p.pipeline);
            push_descriptors(cmd, p);
            record_trace(d, cmd, p, push_of(resolve));
        });
        check_all(read_hits(hits), resolve);
    };
    {
        Pipeline templated = make_pipeline(d);
        const VkDescriptorUpdateTemplate update =
            make_scene_template(d, templated, VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_DESCRIPTOR_SET);
        d.UpdateDescriptorSetWithTemplate(d.device, templated.set, update, &scene);
        check_all(trace(d, templated, hits, push_of(resolve)), resolve);
        d.DestroyDescriptorUpdateTemplate(d.device, update, nullptr);
        destroy_pipeline(d, templated);
    }
    {
        Pipeline pushed = make_pipeline(d, true);
        run_pushed(pushed, [&](VkCommandBuffer cmd, const Pipeline& p) {
            auto as_write = structure<VkWriteDescriptorSetAccelerationStructureKHR>(
                VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR);
            as_write.accelerationStructureCount = 1;
            as_write.pAccelerationStructures = &scene.structure;
            VkWriteDescriptorSet writes[2]{};
            writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[0].pNext = &as_write;
            writes[0].dstBinding = 0;
            writes[0].descriptorCount = 1;
            writes[0].descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
            writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[1].dstBinding = 1;
            writes[1].descriptorCount = 1;
            writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            writes[1].pBufferInfo = &scene.hits;
            d.CmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p.layout, 0, 2, writes);
        });
        const VkDescriptorUpdateTemplate update =
            make_scene_template(d, pushed, VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_PUSH_DESCRIPTORS_KHR);
        run_pushed(pushed, [&](VkCommandBuffer cmd, const Pipeline& p) {
            d.CmdPushDescriptorSetWithTemplateKHR(cmd, update, p.layout, 0, &scene);
        });
        d.DestroyDescriptorUpdateTemplate(d.device, update, nullptr);
        destroy_pipeline(d, pushed);
    }

    destroy_pipeline(d, pipeline);
    destroy_buffer(d, hits);
    destroy_as(d, top_as);
    destroy_buffer(d, instance_buffer);
    destroy_as(d, quad_as);
    destroy_as(d, box_as);
    destroy_buffer(d, box_buffer);
    destroy_buffer(d, index_buffer);
    destroy_buffer(d, vertices);
    check_touching_boxes(d);
    check_extreme_boxes(d);
    check_box_strides(d);
    check_aabb_opaque(d);

    check(d.DeviceWaitIdle(d.device), "vkDeviceWaitIdle");
    d.DestroyDevice(d.device, nullptr);
}

} // namespace

int main(int argc, char** argv) {
    @autoreleasepool {
        const bool on = argc < 2 || std::strcmp(argv[1], "off") != 0;
        setenv("MTL_DEBUG_LAYER", "1", 1);
        setenv("MTL_DEBUG_LAYER_ERROR_MODE", "assert", 1);
        if (on)
            setenv("MESA_KK_EXPERIMENTAL", "ray_tracing", 1);
        else
            unsetenv("MESA_KK_EXPERIMENTAL");
        Device d = open_instance();
        if (!on) {
            check_off(d);
            std::puts("PASS off");
            return 0;
        }
        const auto available = device_extensions(d);
        if (!has_extension(available, VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME)) {
            std::puts("SKIP: this GPU has no ray tracing hardware");
            return kSkip;
        }
        check_on(d, std::getenv("UML_RAY_QUERY_PICTURE"), argc > 2 ? argv[2] : nullptr);
        std::puts("PASS on");
    }
    return 0;
}
