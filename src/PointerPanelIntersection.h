#pragma once

#include <algorithm>
#include <cmath>
#include <numbers>

namespace rpsui::pointer_panel_intersection
{
    struct Vector
    {
        float x{ 0.0f };
        float y{ 0.0f };
        float z{ 0.0f };
    };

    struct Ray
    {
        Vector origin{};
        Vector direction{};
        float maxDistance{ 0.0f };
    };

    struct Panel
    {
        Vector center{};
        Vector right{};
        Vector up{};
        Vector front{};
        float width{ 0.0f };
        float height{ 0.0f };
        // 0 for a flat panel. Otherwise the panel is bent around a cylinder of this radius whose axis runs
        // along up, this far in front of its middle: the middle stays at center, the sides come toward the
        // viewer and the width is kept along the curve. Mods Config FO4 VR's menu is curved this way
        // (F4VR Common Framework's CurvedQuad).
        float curveRadius{ 0.0f };
    };

    struct Hit
    {
        float distance{ 0.0f };
        float horizontal{ 0.0f };
        float vertical{ 0.0f };
        float u{ 0.0f };
        float v{ 0.0f };
        bool inside{ false };
    };

    [[nodiscard]] inline bool finite(Vector value) noexcept
    {
        return std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z);
    }

    [[nodiscard]] inline float dot(Vector left, Vector right) noexcept
    {
        return left.x * right.x + left.y * right.y + left.z * right.z;
    }

    [[nodiscard]] inline Vector subtract(Vector left, Vector right) noexcept
    {
        return { left.x - right.x, left.y - right.y, left.z - right.z };
    }

    [[nodiscard]] inline Vector addScaled(Vector origin, Vector direction, float scale) noexcept
    {
        return {
            origin.x + direction.x * scale,
            origin.y + direction.y * scale,
            origin.z + direction.z * scale,
        };
    }

    // The radius a panel is bent at, 0 for flat. A radius under width / pi is taken as that, so a panel
    // is at most half of its cylinder.
    [[nodiscard]] inline float bendRadius(const Panel& panel) noexcept
    {
        if (!std::isfinite(panel.curveRadius) || !(panel.curveRadius > 0.0f)) return 0.0f;
        return (std::max)(panel.curveRadius, panel.width / std::numbers::pi_v<float>);
    }

    // The point on the panel horizontal along its width from the middle (along the curve) and vertical up,
    // and the panel's right there, which turns along the curve.
    inline void surfaceAt(const Panel& panel, float horizontal, float vertical, Vector& outPoint, Vector& outRight) noexcept
    {
        const float radius = bendRadius(panel);
        if (radius <= 0.0f) {
            outPoint = addScaled(addScaled(panel.center, panel.right, horizontal), panel.up, vertical);
            outRight = panel.right;
            return;
        }
        const float angle = horizontal / radius;
        const float cosine = std::cos(angle), sine = std::sin(angle);
        const Vector axis = addScaled(panel.center, panel.front, radius);
        outPoint = addScaled(addScaled(addScaled(axis, panel.right, radius * sine), panel.front, -radius * cosine), panel.up, vertical);
        outRight = addScaled(addScaled(Vector{}, panel.right, cosine), panel.front, sine);
    }

    // A ray against a curved panel's cylinder, on the half of it the panel lies on: the nearest such
    // point in range, measured along the curve.
    [[nodiscard]] inline bool intersectCurved(const Ray& ray, const Panel& panel, float radius, Hit& outHit) noexcept
    {
        const Vector axis = addScaled(panel.center, panel.front, radius);
        const Vector offset = subtract(ray.origin, axis);
        const Vector flatOffset = addScaled(offset, panel.up, -dot(offset, panel.up));
        const Vector flatDirection = addScaled(ray.direction, panel.up, -dot(ray.direction, panel.up));
        const float a = dot(flatDirection, flatDirection);
        const float b = 2.0f * dot(flatOffset, flatDirection);
        const float c = dot(flatOffset, flatOffset) - radius * radius;
        const float discriminant = b * b - 4.0f * a * c;
        if (!(a > 1.0e-8f) || !(discriminant >= 0.0f)) return false;
        const float root = std::sqrt(discriminant);
        for (const float distance : { (-b - root) / (2.0f * a), (-b + root) / (2.0f * a) }) {
            if (!std::isfinite(distance) || distance < 0.0f || distance > ray.maxDistance) continue;
            const Vector fromAxis = addScaled(offset, ray.direction, distance);
            const float behind = -dot(fromAxis, panel.front);
            if (!(behind > 0.0f)) continue;
            const float horizontal = std::atan2(dot(fromAxis, panel.right), behind) * radius;
            const float vertical = dot(fromAxis, panel.up);
            if (!std::isfinite(horizontal) || !std::isfinite(vertical)) return false;
            outHit.distance = distance;
            outHit.horizontal = horizontal;
            outHit.vertical = vertical;
            outHit.u = horizontal / panel.width + 0.5f;
            outHit.v = 0.5f - vertical / panel.height;
            outHit.inside = std::fabs(horizontal) <= panel.width * 0.5f && std::fabs(vertical) <= panel.height * 0.5f;
            return std::isfinite(outHit.u) && std::isfinite(outHit.v);
        }
        return false;
    }

    [[nodiscard]] inline bool intersect(const Ray& ray, const Panel& panel, Hit& outHit) noexcept
    {
        outHit = {};
        constexpr float kRayPlaneEpsilon = 0.0001f;
        if (!finite(ray.origin) || !finite(ray.direction) || !finite(panel.center) ||
            !finite(panel.right) || !finite(panel.up) || !finite(panel.front) ||
            !std::isfinite(ray.maxDistance) || ray.maxDistance <= 0.0f ||
            !std::isfinite(panel.width) || panel.width <= 0.0f ||
            !std::isfinite(panel.height) || panel.height <= 0.0f) {
            return false;
        }
        if (const float radius = bendRadius(panel); radius > 0.0f) {
            return intersectCurved(ray, panel, radius, outHit);
        }

        const float denominator = dot(ray.direction, panel.front);
        if (!std::isfinite(denominator) || std::fabs(denominator) < kRayPlaneEpsilon) {
            return false;
        }
        const float distance = dot(subtract(panel.center, ray.origin), panel.front) / denominator;
        if (!std::isfinite(distance) || distance < 0.0f || distance > ray.maxDistance) {
            return false;
        }

        const Vector panelOffset = subtract(addScaled(ray.origin, ray.direction, distance), panel.center);
        const float horizontal = dot(panelOffset, panel.right);
        const float vertical = dot(panelOffset, panel.up);
        if (!std::isfinite(horizontal) || !std::isfinite(vertical)) {
            return false;
        }
        outHit.distance = distance;
        outHit.horizontal = horizontal;
        outHit.vertical = vertical;
        outHit.u = horizontal / panel.width + 0.5f;
        outHit.v = 0.5f - vertical / panel.height;
        outHit.inside = std::fabs(horizontal) <= panel.width * 0.5f &&
                        std::fabs(vertical) <= panel.height * 0.5f;
        return std::isfinite(outHit.u) && std::isfinite(outHit.v);
    }

    [[nodiscard]] inline bool intersects(const Ray& ray, const Panel& panel) noexcept
    {
        Hit hit{};
        return intersect(ray, panel, hit) && hit.inside;
    }
}
