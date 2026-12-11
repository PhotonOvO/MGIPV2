#include "DebugDraw.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <functional>
#include <numbers>

namespace demo {
namespace {

constexpr float pi = std::numbers::pi_v<float>;
constexpr glm::quat identity{1, 0, 0, 0};

bool positive(float value)
{
  return std::isfinite(value) && value > 0.0f;
}

glm::quat unitRotation(glm::quat rotation)
{
  const float length = glm::length(rotation);
  return positive(length) ? rotation / length : identity;
}

glm::vec3 perpendicular(glm::vec3 axis)
{
  const glm::vec3 reference = std::abs(axis.z) < 0.9f
      ? glm::vec3(0, 0, 1) : glm::vec3(0, 1, 0);
  return glm::normalize(glm::cross(reference, axis));
}

using Glyph = std::array<uint8_t, 7>;
constexpr std::string_view glyphCharacters = "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-+:/_?";
constexpr Glyph glyphs[]{
    {14,17,17,31,17,17,17}, {30,17,17,30,17,17,30}, {14,17,16,16,16,17,14},
    {30,17,17,17,17,17,30}, {31,16,16,30,16,16,31}, {31,16,16,30,16,16,16},
    {14,17,16,23,17,17,15}, {17,17,17,31,17,17,17}, {14,4,4,4,4,4,14},
    {7,2,2,2,18,18,12}, {17,18,20,24,20,18,17}, {16,16,16,16,16,16,31},
    {17,27,21,21,17,17,17}, {17,25,21,19,17,17,17}, {14,17,17,17,17,17,14},
    {30,17,17,30,16,16,16}, {14,17,17,17,21,18,13}, {30,17,17,30,20,18,17},
    {15,16,16,14,1,1,30}, {31,4,4,4,4,4,4}, {17,17,17,17,17,17,14},
    {17,17,17,17,17,10,4}, {17,17,17,21,21,21,10}, {17,17,10,4,10,17,17},
    {17,17,10,4,4,4,4}, {31,1,2,4,8,16,31},
    {14,17,19,21,25,17,14}, {4,12,4,4,4,4,14}, {14,17,1,2,4,8,31},
    {30,1,1,14,1,1,30}, {2,6,10,18,31,2,2}, {31,16,16,30,1,1,30},
    {14,16,16,30,17,17,14}, {31,1,2,4,8,8,8}, {14,17,17,14,17,17,14},
    {14,17,17,15,1,1,14}, {0,0,0,0,0,0,4}, {0,0,0,31,0,0,0},
    {0,4,4,31,4,4,0}, {0,0,4,0,4,0,0}, {1,1,2,4,8,16,16},
    {0,0,0,0,0,0,31}, {14,17,1,2,4,0,4}};
static_assert(std::size(glyphs) == glyphCharacters.size());

const Glyph& bitmap(char character)
{
  static constexpr Glyph blank{};
  if (character == ' ') return blank;
  if (character >= 'a' && character <= 'z') character -= 'a' - 'A';
  const std::size_t index = glyphCharacters.find(character);
  return glyphs[index == std::string_view::npos ? glyphCharacters.size() - 1 : index];
}

// Visit horizontal runs to use two triangles per run, rather than per cell.
template <class Visit>
void textRuns(std::string_view label, Visit visit)
{
  glm::vec2 cursor(0.0f);
  for (const char character : label) {
    if (character == '\r') continue;
    if (character == '\n') {
      cursor.x = 0.0f;
      cursor.y += 9.0f;
      continue;
    }
    const auto& rows = bitmap(character);
    for (unsigned y = 0; y < rows.size(); ++y) {
      for (unsigned x = 0; x < 5;) {
        const auto set = [&](unsigned column) { return (rows[y] & (16u >> column)) != 0; };
        if (!set(x)) {
          ++x;
          continue;
        }
        const unsigned start = x++;
        while (x < 5 && set(x)) ++x;
        visit(cursor + glm::vec2(start, y), cursor + glm::vec2(x, y + 1));
      }
    }
    cursor.x += 6.0f;
  }
}

} // namespace

bool DebugDrawBatch::fits(std::size_t count) const
{
  return count <= kMaxDebugDrawCommands - m_commands.size();
}

void DebugDrawBatch::lines(std::span<const DebugDrawCommand> commands)
{
  if (!fits(commands.size()) || commands.empty()) return;
  // Copy each command before appending. reserve() can invalidate a span into
  // this batch, so preserve its offset across the allocation.
  const auto less = std::less<const DebugDrawCommand*>{};
  const bool aliases = !m_commands.empty() && !less(commands.data(), m_commands.data()) &&
      less(commands.data(), m_commands.data() + m_commands.size());
  const auto offset = aliases ? commands.data() - m_commands.data() : 0;
  m_commands.reserve(m_commands.size() + commands.size());
  if (aliases) commands = {m_commands.data() + offset, commands.size()};
  for (const DebugDrawCommand command : commands) {
    if (command.primitive == DebugDrawPrimitive::line) m_commands.push_back(command);
  }
}

void DebugDrawBatch::line(glm::vec3 a, glm::vec3 b, DebugDrawStyle style)
{
  if (fits(1) && a != b) {
    m_commands.push_back({DebugDrawPrimitive::line, a, b, {}, style.color, style.width, style.depth});
  }
}

void DebugDrawBatch::triangle(glm::vec3 a, glm::vec3 b, glm::vec3 c, DebugDrawStyle style)
{
  if (fits(1) && a != b && b != c && a != c) {
    m_commands.push_back({DebugDrawPrimitive::triangle, a, b, c, style.color, style.width, style.depth});
  }
}

void DebugDrawBatch::mesh(std::span<const glm::vec3> vertices,
                          std::span<const uint32_t> indices, DebugDrawStyle style)
{
  if (indices.size() % 3 != 0 || !fits(indices.size() / 3) ||
      std::any_of(indices.begin(), indices.end(), [&](uint32_t i) { return i >= vertices.size(); })) {
    return;
  }
  for (std::size_t i = 0; i < indices.size(); i += 3) {
    triangle(vertices[indices[i]], vertices[indices[i + 1]], vertices[indices[i + 2]], style);
  }
}

void DebugDrawBatch::polyline(std::span<const glm::vec3> points, bool closed, DebugDrawStyle style)
{
  if (points.size() < 2 || !fits(points.size() - 1 + (closed && points.size() > 2))) return;
  for (std::size_t i = 1; i < points.size(); ++i) line(points[i - 1], points[i], style);
  if (closed && points.size() > 2) line(points.back(), points.front(), style);
}

void DebugDrawBatch::point(glm::vec3 center, float size, DebugDrawStyle style)
{
  crosshairs(center, identity, size, style);
}

void DebugDrawBatch::crosshairs(glm::vec3 center, glm::quat rotation, float size, DebugDrawStyle style)
{
  if (!positive(size) || !fits(3)) return;
  rotation = unitRotation(rotation);
  for (int axis = 0; axis < 3; ++axis) {
    glm::vec3 offset(0.0f);
    offset[axis] = size * 0.5f;
    offset = rotation * offset;
    line(center - offset, center + offset, style);
  }
}

void DebugDrawBatch::axes(glm::vec3 origin, glm::quat rotation, float length, DebugDrawStyle style)
{
  if (!positive(length) || !fits(3)) return;
  rotation = unitRotation(rotation);
  for (int axis = 0; axis < 3; ++axis) {
    glm::vec3 offset(0.0f);
    offset[axis] = length;
    style.color = glm::vec4(0, 0, 0, style.color.a);
    style.color[axis] = 1.0f;
    line(origin, origin + rotation * offset, style);
  }
}

void DebugDrawBatch::arrow(glm::vec3 start, glm::vec3 end, float headLength, DebugDrawStyle style)
{
  const float length = glm::length(end - start);
  if (!positive(length) || !positive(headLength) || !fits(5)) return;
  headLength = std::min(headLength, length);
  const glm::vec3 axis = (end - start) / length;
  const glm::vec3 u = perpendicular(axis) * (headLength * 0.5f);
  const glm::vec3 v = glm::cross(axis, u);
  const glm::vec3 base = end - axis * headLength;
  line(start, end, style);
  for (glm::vec3 offset : {u, -u, v, -v}) line(end, base + offset, style);
}

void DebugDrawBatch::ray(glm::vec3 start, glm::vec3 direction, float length, DebugDrawStyle style)
{
  const float directionLength = glm::length(direction);
  if (positive(length) && positive(directionLength)) {
    line(start, start + (direction / directionLength) * length, style);
  }
}

void DebugDrawBatch::edges(const glm::vec3 (&corners)[8], DebugDrawStyle style)
{
  if (!fits(12)) return;
  for (unsigned axis : {1u, 2u, 4u}) {
    for (unsigned i = 0; i < 8; ++i) {
      if ((i & axis) == 0) line(corners[i], corners[i | axis], style);
    }
  }
}

void DebugDrawBatch::box(glm::vec3 center, glm::vec3 e, glm::quat rotation,
                         DebugDrawStyle style, DebugDrawFill fill)
{
  if (!positive(e.x) || !positive(e.y) || !positive(e.z)) return;
  rotation = unitRotation(rotation);
  glm::vec3 corners[8];
  for (unsigned i = 0; i < 8; ++i) {
    corners[i] = center + rotation * glm::vec3(
        i & 1u ? e.x : -e.x, i & 2u ? e.y : -e.y, i & 4u ? e.z : -e.z);
  }
  if (fill == DebugDrawFill::wire) {
    edges(corners, style);
  } else {
    static constexpr uint32_t indices[]{
      0, 2, 3, 0, 3, 1, 4, 5, 7, 4, 7, 6,
      0, 1, 5, 0, 5, 4, 2, 6, 7, 2, 7, 3,
      0, 4, 6, 0, 6, 2, 1, 3, 7, 1, 7, 5};
    mesh(corners, indices, style);
  }
}

void DebugDrawBatch::surface(glm::vec3 origin, glm::vec3 axis, glm::vec2 scale,
                             std::span<const glm::vec2> profile, DebugDrawStyle style,
                             DebugDrawFill fill, unsigned segments)
{
  const float length = glm::length(axis);
  if (!positive(length)) return;
  segments = std::clamp(segments, 4u, 64u);
  axis /= length;
  const glm::vec3 u = perpendicular(axis) * scale.x;
  const glm::vec3 v = glm::cross(axis, perpendicular(axis)) * scale.y;
  const auto vertex = [&](glm::vec2 ring, unsigned segment) {
    const float angle = 2.0f * pi * float(segment % segments) / float(segments);
    return origin + axis * ring.x + ring.y * (std::cos(angle) * u + std::sin(angle) * v);
  };
  if (fill == DebugDrawFill::solid) {
    std::size_t triangleCount = 0;
    for (std::size_t i = 1; i < profile.size(); ++i) {
      triangleCount += segments * ((profile[i - 1].y > 0) + (profile[i].y > 0));
    }
    if (!fits(triangleCount)) return;
    for (std::size_t i = 1; i < profile.size(); ++i) {
      for (unsigned j = 0; j < segments; ++j) {
        const auto a = vertex(profile[i - 1], j);
        const auto b = vertex(profile[i - 1], j + 1);
        const auto c = vertex(profile[i], j);
        const auto d = vertex(profile[i], j + 1);
        triangle(a, b, c, style);
        triangle(b, d, c, style);
      }
    }
  } else {
    const auto rings = std::count_if(profile.begin(), profile.end(),
                                    [](auto ring) { return ring.y > 0; });
    if (!fits(rings * segments + 4 * (profile.size() - 1))) return;
    for (auto ring : profile) {
      if (ring.y == 0) continue;
      for (unsigned j = 0; j < segments; ++j) line(vertex(ring, j), vertex(ring, j + 1), style);
    }
    for (std::size_t i = 1; i < profile.size(); ++i) {
      for (unsigned j = 0; j < 4; ++j) {
        const unsigned segment = j * segments / 4;
        line(vertex(profile[i - 1], segment), vertex(profile[i], segment), style);
      }
    }
  }
}

void DebugDrawBatch::sphere(glm::vec3 center, float radius, DebugDrawStyle style,
                            DebugDrawFill fill, unsigned segments)
{
  capsule(center, radius, radius, identity, style, fill, segments);
}

void DebugDrawBatch::capsule(glm::vec3 center, float halfHeight, float radius,
                             glm::quat rotation, DebugDrawStyle style, DebugDrawFill fill,
                             unsigned segments)
{
  if (!positive(radius) || !std::isfinite(halfHeight) || halfHeight < radius) return;
  const float core = halfHeight - radius;
  const unsigned steps = std::clamp(segments / 4, 2u, 8u);
  std::array<glm::vec2, 18> profile;
  std::size_t count = 0;
  profile[count++] = {-halfHeight, 0};
  for (unsigned i = 1; i <= steps; ++i) {
    const float angle = -pi * 0.5f * float(steps - i) / float(steps);
    profile[count++] = {-core + radius * std::sin(angle), radius * std::cos(angle)};
  }
  for (unsigned i = core > 0 ? 0 : 1; i < steps; ++i) {
    const float angle = pi * 0.5f * float(i) / float(steps);
    profile[count++] = {core + radius * std::sin(angle), radius * std::cos(angle)};
  }
  profile[count++] = {halfHeight, 0};
  surface(center, unitRotation(rotation) * glm::vec3(0, 0, 1), {1, 1},
          std::span(profile).first(count), style, fill, segments);
}

void DebugDrawBatch::cylinder(glm::vec3 start, glm::vec3 end, float radius,
                              DebugDrawStyle style, DebugDrawFill fill, unsigned segments)
{
  const float length = glm::length(end - start);
  if (!positive(radius) || !positive(length)) return;
  const std::array profile{glm::vec2(0, 0), glm::vec2(0, radius),
                           glm::vec2(length, radius), glm::vec2(length, 0)};
  const auto rings = std::span(profile);
  surface(start, end - start, {1, 1}, fill == DebugDrawFill::solid ? rings : rings.subspan(1, 2),
          style, fill, segments);
}

void DebugDrawBatch::cone(glm::vec3 origin, glm::vec3 direction, float length, glm::vec2 angles,
                          DebugDrawStyle style, DebugDrawFill fill, unsigned segments)
{
  if (!positive(length) || !positive(angles.x) || !positive(angles.y) ||
      angles.x >= pi || angles.y >= pi) return;
  const std::array profile{glm::vec2(0, 0), glm::vec2(length, 1), glm::vec2(length, 0)};
  surface(origin, direction, length * glm::tan(angles * 0.5f),
          std::span(profile).first(fill == DebugDrawFill::solid ? 3 : 2), style, fill, segments);
}

void DebugDrawBatch::circle(glm::vec3 center, glm::vec3 normal, float radius,
                            DebugDrawStyle style, DebugDrawFill fill, unsigned segments)
{
  if (!positive(radius)) return;
  const std::array profile{glm::vec2(0, 0), glm::vec2(0, radius)};
  const auto rings = std::span(profile);
  surface(center, normal, {1, 1}, fill == DebugDrawFill::solid ? rings : rings.last(1),
          style, fill, segments);
}

void DebugDrawBatch::frustum(const glm::mat4& clipToWorld, DebugDrawStyle style)
{
  glm::vec3 corners[8];
  for (unsigned i = 0; i < 8; ++i) {
    const auto p = clipToWorld * glm::vec4(i & 1u ? 1 : -1, i & 2u ? 1 : -1, i & 4u ? 1 : 0, 1);
    if (!std::isfinite(p.w) || std::abs(p.w) < 1e-7f) return;
    corners[i] = glm::vec3(p) / p.w;
  }
  edges(corners, style);
}

bool DebugDrawView::contains(glm::vec3 anchor) const
{
  const glm::vec4 clip = worldToClip * glm::vec4(anchor, 1.0f);
  return clip.w > 0 && std::abs(clip.x) <= clip.w && std::abs(clip.y) <= clip.w &&
      clip.z >= 0 && clip.z <= clip.w;
}

void DebugDrawBatch::text(const DebugDrawView& view, glm::vec3 anchor, std::string_view label,
                          float height, DebugDrawStyle style, glm::vec2 offset,
                          glm::vec4 shadow, bool cullAnchor)
{
  if (label.size() > kMaxDebugDrawCommands || !positive(height) ||
      !positive(view.extentPixels.x) || !positive(view.extentPixels.y) ||
      (cullAnchor && !view.contains(anchor))) return;
  const auto clip = view.worldToClip * glm::vec4(anchor, 1);
  if (!positive(clip.w) || clip.z < 0 || clip.z > clip.w) return;
  std::size_t commands = 0;
  textRuns(label, [&](auto, auto) { commands += shadow.a > 0 ? 4 : 2; });
  if (!fits(commands)) return;

  // Unproject at the anchor's clip depth so the quad stays screen-aligned
  // and can participate in the same scene-depth test as other primitives.
  const glm::vec2 ndcPerPixel(2.0f / view.extentPixels.x,
                             (view.ndcYDown ? 2.0f : -2.0f) / view.extentPixels.y);
  const auto world = [&](glm::vec2 pixel) {
    const glm::vec2 xy = glm::vec2(clip) + pixel * ndcPerPixel * clip.w;
    const glm::vec4 p = view.clipToWorld * glm::vec4(xy, clip.z, clip.w);
    return glm::vec3(p) / p.w;
  };
  const auto emit = [&](glm::vec2 shift, DebugDrawStyle glyphStyle) {
    textRuns(label, [&](glm::vec2 topLeft, glm::vec2 bottomRight) {
      const glm::vec2 a = shift + topLeft * (height / 7.0f);
      const glm::vec2 b = shift + bottomRight * (height / 7.0f);
      const auto p0 = world(a);
      const auto p1 = world({b.x, a.y});
      const auto p2 = world(b);
      const auto p3 = world({a.x, b.y});
      triangle(p0, p1, p2, glyphStyle);
      triangle(p0, p2, p3, glyphStyle);
    });
  };
  if (shadow.a > 0) emit(offset + glm::vec2(1.0f), {shadow, style.width, style.depth});
  emit(offset, style);
}

void DebugDrawBatch::grid(glm::vec3 center, glm::quat rotation, unsigned halfCells,
                          float spacing, DebugDrawStyle style)
{
  if (!positive(spacing) || halfCells == 0 || halfCells > (kMaxDebugDrawCommands - 2) / 4 ||
      !fits(halfCells * 4 + 2)) return;
  rotation = unitRotation(rotation);
  const float extent = float(halfCells) * spacing;
  for (int cell = -int(halfCells); cell <= int(halfCells); ++cell) {
    const float t = float(cell) * spacing;
    line(center + rotation * glm::vec3(-extent, t, 0), center + rotation * glm::vec3(extent, t, 0), style);
    line(center + rotation * glm::vec3(t, -extent, 0), center + rotation * glm::vec3(t, extent, 0), style);
  }
}

} // namespace demo
