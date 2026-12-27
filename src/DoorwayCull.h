#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace Portal::DoorwayCull
{
	struct Vec3
	{
		double x{}, y{}, z{};

		[[nodiscard]] constexpr Vec3 operator+(const Vec3& o) const noexcept { return { x + o.x, y + o.y, z + o.z }; }
		[[nodiscard]] constexpr Vec3 operator-(const Vec3& o) const noexcept { return { x - o.x, y - o.y, z - o.z }; }
		[[nodiscard]] constexpr Vec3 operator*(double s) const noexcept { return { x * s, y * s, z * s }; }

		[[nodiscard]] bool Finite() const noexcept
		{
			return std::isfinite(x) && std::isfinite(y) && std::isfinite(z);
		}
	};

	[[nodiscard]] constexpr double Dot(const Vec3& a, const Vec3& b) noexcept
	{
		return a.x * b.x + a.y * b.y + a.z * b.z;
	}

	[[nodiscard]] constexpr Vec3 Cross(const Vec3& a, const Vec3& b) noexcept
	{
		return {
			a.y * b.z - a.z * b.y,
			a.z * b.x - a.x * b.z,
			a.x * b.y - a.y * b.x
		};
	}

	// Inward-positive world-space plane: SignedDist(p) >= 0 means inside half-space.
	struct Plane
	{
		double nx{}, ny{}, nz{}, d{};

		[[nodiscard]] bool Valid() const noexcept
		{
			if (!std::isfinite(nx) || !std::isfinite(ny) || !std::isfinite(nz) || !std::isfinite(d)) {
				return false;
			}
			const double lenSq = nx * nx + ny * ny + nz * nz;
			return lenSq >= 0.98 && lenSq <= 1.02;
		}

		[[nodiscard]] constexpr double SignedDist(const Vec3& p) const noexcept
		{
			return nx * p.x + ny * p.y + nz * p.z + d;
		}
	};

	struct RawNiPlane
	{
		double nx{}, ny{}, nz{}, constant{};
	};

	struct Aperture
	{
		Vec3   center{};
		Vec3   inward{ 0.0, 1.0, 0.0 };
		Vec3   right{ 1.0, 0.0, 0.0 };
		Vec3   up{ 0.0, 0.0, 1.0 };
		double halfWidth{};
		double halfHeight{};

		[[nodiscard]] bool Valid() const noexcept
		{
			if (!center.Finite() || !inward.Finite() || !right.Finite() || !up.Finite() ||
			    !std::isfinite(halfWidth) || !std::isfinite(halfHeight) ||
			    halfWidth <= 0.0 || halfHeight <= 0.0) {
				return false;
			}
			const double inLen = Dot(inward, inward);
			const double rtLen = Dot(right, right);
			const double upLen = Dot(up, up);
			return inLen >= 0.98 && inLen <= 1.02 &&
			       rtLen >= 0.98 && rtLen <= 1.02 &&
			       upLen >= 0.98 && upLen <= 1.02;
		}
	};

	// Self-verifying 6-plane world-space camera frustum built from RE::NiFrustumPlanes.
	// Automatically detects and proves exact NiPlane constant sign (dot(n,p) - c vs + c)
	// against known interior/behind-near/eye points; conservatively fails closed (verified=false)
	// on any non-standard or orthographic projection so culling never causes false blackouts.
	struct CameraFrustum
	{
		std::array<Plane, 6> planes{};
		std::uint32_t        activeMask{};
		bool                 verified{};

		[[nodiscard]] static CameraFrustum BuildAndVerify(
			const std::array<RawNiPlane, 6>& raw,
			std::uint32_t                    activeMask,
			const Vec3&                      eye,
			const Vec3&                      fwd,
			double                           fNear,
			double                           fFar,
			bool                             ortho) noexcept
		{
			CameraFrustum out{};
			if (ortho || !eye.Finite() || !fwd.Finite() ||
			    !std::isfinite(fNear) || !std::isfinite(fFar) || fNear <= 0.0 || fFar <= fNear + 1.0) {
				return out;
			}
			const double fwdLenSq = Dot(fwd, fwd);
			if (fwdLenSq < 0.98 || fwdLenSq > 1.02) {
				return out;
			}
			// Require kNear (bit 0) and all 4 side planes (bits 2..5) active.
			constexpr std::uint32_t kRequired = (1u << 0) | (1u << 2) | (1u << 3) | (1u << 4) | (1u << 5);
			if ((activeMask & kRequired) != kRequired) {
				return out;
			}

			const double span = fFar - fNear;
			const double sampleDist = fNear + std::min(std::max(16.0, fNear * 2.0), std::min(512.0, span * 0.5));
			const Vec3   insidePt = eye + fwd * sampleDist;
			const Vec3   behindPt = eye - fwd * std::max(32.0, fNear);
			const double nearEyeTol = std::max(2.0, fNear * 0.25);

			// Try all 4 (normalSign, constSign) conventions starting with standard inward NetImmerse (+1, -1).
			// Strictly pin kNear (dot(n,fwd) > 0.98 and SignedDist(eye) ~= -fNear) and all 4 side planes
			// passing through eye; treat kFar (bit 1) as optional so infinite/reverse-Z far planes never
			// invalidate an otherwise proven frustum.
			constexpr double kSigns[4][2] = {
				{  1.0, -1.0 },
				{  1.0,  1.0 },
				{ -1.0,  1.0 },
				{ -1.0, -1.0 }
			};
			for (const auto& sc : kSigns) {
				const double nSign = sc[0];
				const double cSign = sc[1];
				std::array<Plane, 6> candidate{};
				std::uint32_t        keptMask = 0u;
				bool                 ok = true;
				for (int i = 0; i < 6; ++i) {
					if ((activeMask & (1u << i)) == 0u) {
						continue;
					}
					const Plane p{ nSign * raw[i].nx, nSign * raw[i].ny, nSign * raw[i].nz, cSign * raw[i].constant };
					if (i == 1) {
						// Optional kFar plane: keep only if valid and oriented opposite fwd with insidePt inside.
						if (p.Valid() && Dot({ p.nx, p.ny, p.nz }, fwd) < -0.98 && p.SignedDist(insidePt) > 0.0) {
							candidate[i] = p;
							keptMask |= (1u << 1);
						}
						continue;
					}
					if (!p.Valid()) {
						ok = false;
						break;
					}
					if (!(p.SignedDist(insidePt) > 0.0)) {
						ok = false;
						break;
					}
					if (i == 0) {
						if (!(Dot({ p.nx, p.ny, p.nz }, fwd) > 0.98) ||
						    !(p.SignedDist(behindPt) < 0.0) ||
						    std::abs(p.SignedDist(eye) + fNear) > nearEyeTol) {
							ok = false;
							break;
						}
					} else if (std::abs(p.SignedDist(eye)) > 4.0) {
						// All 4 perspective side planes (kLeft=2, kRight=3, kTop=4, kBottom=5) pass through eye.
						ok = false;
						break;
					}
					candidate[i] = p;
					keptMask |= (1u << i);
				}
				if (ok && (keptMask & kRequired) == kRequired) {
					out.planes = candidate;
					out.activeMask = keptMask;
					out.verified = true;
					return out;
				}
			}
			return out;
		}
	};

	// Layer 1 (O(1) whole-doorway frustum check):
	// Returns false ONLY when it is mathematically proven that all 4 expanded doorway corners
	// lie strictly outside at least one verified camera frustum plane (SAT half-space test),
	// AND the camera is safely on the host side (eyeDist <= -nearEyeGuard).
	// Even a doorway larger than the screen whose corners lie outside opposite sides returns true.
	[[nodiscard]] inline bool ApertureInCameraFrustum(
		const CameraFrustum& frustum,
		const Aperture&      door,
		const Vec3&          eye,
		double               apertureMargin = 12.0,
		double               nearEyeGuard = 24.0) noexcept
	{
		if (!frustum.verified || !door.Valid() || !eye.Finite() ||
		    !std::isfinite(apertureMargin) || apertureMargin < 0.0 ||
		    !std::isfinite(nearEyeGuard) || nearEyeGuard < 0.0) {
			return true;
		}
		const double eyeDist = Dot(eye - door.center, door.inward);
		if (!std::isfinite(eyeDist) || eyeDist > -nearEyeGuard) {
			return true;
		}
		const double hw = door.halfWidth + apertureMargin;
		const double hh = door.halfHeight + apertureMargin;
		const Vec3   rx = door.right * hw;
		const Vec3   uy = door.up * hh;
		const Vec3   corners[4] = {
			door.center - rx + uy,
			door.center + rx + uy,
			door.center + rx - uy,
			door.center - rx - uy
		};
		for (int i = 0; i < 6; ++i) {
			if ((frustum.activeMask & (1u << i)) == 0u) {
				continue;
			}
			bool allOutside = true;
			for (const auto& c : corners) {
				if (!(frustum.planes[i].SignedDist(c) < 0.0)) {
					allOutside = false;
					break;
				}
			}
			if (allOutside) {
				return false;
			}
		}
		return true;
	}

	// Layer 2 (conservative 5-plane doorway sub-frustum for CPU node/geometry early culling):
	// Expands doorway opening by `apertureMargin` and shifts doorway plane back by `apertureMargin`
	// so objects near the threshold or frame edge always pass through to exact GPU DoorClip.
	[[nodiscard]] inline bool BuildConservativeDoorwayPlanes(
		const Aperture& door,
		const Vec3&     eye,
		Plane           out[5],
		double          apertureMargin = 4.0,
		double          nearEyeGuard = 24.0) noexcept
	{
		if (!door.Valid() || !eye.Finite() ||
		    !std::isfinite(apertureMargin) || apertureMargin < 0.0 ||
		    !std::isfinite(nearEyeGuard) || nearEyeGuard < 0.0) {
			return false;
		}
		const double eyeDist = Dot(eye - door.center, door.inward);
		if (!std::isfinite(eyeDist) || eyeDist > -nearEyeGuard) {
			return false;
		}
		const double hw = door.halfWidth + apertureMargin;
		const double hh = door.halfHeight + apertureMargin;
		const Vec3   rx = door.right * hw;
		const Vec3   uy = door.up * hh;
		const Vec3   corners[4] = {
			door.center - rx + uy,  // tl
			door.center + rx + uy,  // tr
			door.center + rx - uy,  // br
			door.center - rx - uy   // bl
		};

		const Vec3   ray = door.center - eye;
		const double rayDepth = std::max(2.0, Dot(ray, door.inward));
		const Vec3   insideRef = door.center + ray * (16.0 / rayDepth);

		// Plane 0: doorway plane shifted back by apertureMargin along -inward (conservative).
		const Vec3 frontPt = door.center - door.inward * apertureMargin;
		out[0] = { door.inward.x, door.inward.y, door.inward.z, -Dot(door.inward, frontPt) };
		if (!out[0].Valid() || !(out[0].SignedDist(insideRef) > 0.0)) {
			return false;
		}

		// Planes 1..4: side planes from eye through expanded doorway edges (top, right, bottom, left).
		for (int i = 0; i < 4; ++i) {
			const Vec3& a = corners[i];
			const Vec3& b = corners[(i + 1) % 4];
			Vec3        n = Cross(a - eye, b - eye);
			const double lenSq = Dot(n, n);
			if (!std::isfinite(lenSq) || lenSq <= 1e-12) {
				return false;
			}
			const double invLen = 1.0 / std::sqrt(lenSq);
			n = n * invLen;
			double d = -Dot(n, eye);
			if (Dot(n, insideRef) + d < 0.0) {
				n = n * -1.0;
				d = -d;
			}
			out[i + 1] = { n.x, n.y, n.z, d };
			if (!out[i + 1].Valid() || !(out[i + 1].SignedDist(insideRef) > 0.0)) {
				return false;
			}
		}
		return true;
	}

	// Returns true ONLY when the bounding sphere is valid and strictly outside at least one
	// conservative doorway plane with an extra safety cushion. Invalid/zero/negative bounds
	// ALWAYS return false (never cull).
	[[nodiscard]] inline bool SphereOutsideDoorway(
		const Plane planes[5],
		const Vec3& center,
		double      radius,
		double      minMargin = 8.0,
		double      relMargin = 0.05) noexcept
	{
		if (!center.Finite() || !std::isfinite(radius) || radius <= 0.0 || radius > 50000.0) {
			return false;
		}
		const double padded = radius + std::max(minMargin, radius * relMargin);
		for (int i = 0; i < 5; ++i) {
			if (planes[i].SignedDist(center) <= -padded) {
				return true;
			}
		}
		return false;
	}
}
