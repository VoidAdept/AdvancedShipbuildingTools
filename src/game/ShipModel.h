#pragma once
// =====================================================================================================
// ShipModel.h -- a plain-data picture of the ship in the builder
// =====================================================================================================
//
// One picture of the ship in the builder, rebuilt from the game every update: every part, every
// piece of it, and every attachment node on each piece, with where each is and which way it faces.
// Plain data: built on the game thread by Runtime::BuildModel, read by everything else.

#include <cstdint>
#include <string>
#include <vector>

#include "core/Math.h"
#include "core/ShipGeometry.h"

namespace sac::model
{
	struct Node
	{
		std::uint32_t  id{ 0 };          // node ID on the piece's snap template
		std::uintptr_t form{ 0 };        // BGSSnapTemplateNode* (decides what it mates with)
		bool           active{ false };  // the builder's snap search uses it on this part
		Vec3           local;            // position, piece frame (from the game's record lookup)
		Vec3           recordRot;        // rotation in its record, degrees
		Vec3           facing;           // the way it faces, piece frame (record, oriented away from the part's middle)
		Vec3           world;            // position in the ship (a shifted model's nodes stay where they were)
		Vec3           worldFacing;      // unit, ship space
		// the link the game records on this node (0: none)
		std::uint32_t  linkPiece{ 0 };
		std::uint32_t  linkNode{ 0 };
		float          linkGap{ -1.0f };  // distance to the partner node (-1: partner unknown)
	};

	struct Piece
	{
		std::uintptr_t    ref{ 0 };
		std::uint32_t     formID{ 0 };
		std::uint32_t     baseID{ 0 };
		bool              primary{ false };  // the part's main model (its own attachment nodes)
		geom::Pose        pose;              // the reference: position + engine matrix of its angle
		Vec3              angle;             // radians, as stored
		bool              has3D{ false };
		geom::Pose        pose3D;            // its 3D's world transform (may sit in a space of its own)
		Vec3              offset3D;          // pose3D.t - pose.t
		Vec3              boundCentre;       // 3D world bound (sphere), ship space via offset3D
		float             boundRadius{ 0.0f };
		Vec3              local;             // where it sits in the part's frame
		std::vector<Node> nodes;
	};

	struct Part
	{
		std::uint32_t      rootFormID{ 0 };  // the module's root reference (what the rest of the mod keys on)
		std::uint32_t      partID{ 0 };      // blueprint part ID
		bool               hasPartID{ false };
		std::string        label;
		int                tableIndex{ -1 };  // entry in the builder's part table (-1: not listed)
		geom::Pose         pose;              // the root's pose
		Vec3               shift;             // the mod's shift of the model (its nodes stay put)
		bool               turnedByMod{ false };
		Vec3               boundCentre;       // all pieces' bounds together (sphere)
		float              boundRadius{ 0.0f };
		Vec3               boxMin, boxMax;    // ship-space box around the pieces' bounds
		std::vector<Piece> pieces;
	};

	struct Ship
	{
		std::uint64_t     builtMs{ 0 };
		std::uint64_t     generation{ 0 };  // bumps when parts, pieces or nodes change
		bool              fromTable{ false };  // node use read from the builder's part table
		std::vector<Part> parts;

		[[nodiscard]] const Part* PartOf(std::uint32_t a_rootFormID) const noexcept
		{
			for (const auto& p : parts) {
				if (p.rootFormID == a_rootFormID) {
					return &p;
				}
			}
			return nullptr;
		}

		[[nodiscard]] const Piece* PieceOf(std::uint32_t a_formID) const noexcept
		{
			for (const auto& p : parts) {
				for (const auto& piece : p.pieces) {
					if (piece.formID == a_formID) {
						return &piece;
					}
				}
			}
			return nullptr;
		}

		[[nodiscard]] const Node* NodeOf(std::uint32_t a_pieceFormID, std::uint32_t a_node) const noexcept
		{
			if (const auto* piece = PieceOf(a_pieceFormID)) {
				for (const auto& n : piece->nodes) {
					if (n.id == a_node) {
						return &n;
					}
				}
			}
			return nullptr;
		}

		[[nodiscard]] std::size_t NodeCount(bool a_activeOnly) const noexcept
		{
			std::size_t n = 0;
			for (const auto& p : parts) {
				for (const auto& piece : p.pieces) {
					for (const auto& node : piece.nodes) {
						n += !a_activeOnly || node.active;
					}
				}
			}
			return n;
		}
	};

	// Fills in what follows from each piece's pose and nodes' records: facing oriented away from the
	// part's middle, world positions and directions, the pieces' places in the part, and bounds.
	inline void Derive(Part& a_part)
	{
		// the middle of the part's active nodes, in the ship (as the snap rule orients facings)
		Vec3        mid{};
		std::size_t count = 0;
		for (const auto& piece : a_part.pieces) {
			for (const auto& n : piece.nodes) {
				if (n.active) {
					mid = mid + piece.pose(n.local);
					++count;
				}
			}
		}
		if (count) {
			mid = mid * (1.0f / static_cast<float>(count));
		}
		const geom::Pose toPart = a_part.pose.Inverse();
		Vec3             lo{ 1e30f, 1e30f, 1e30f }, hi{ -1e30f, -1e30f, -1e30f };
		bool             anyBound = false;
		for (auto& piece : a_part.pieces) {
			piece.local = toPart(piece.pose.t);
			const geom::Pose nodePose{ piece.pose.r, piece.pose.t - a_part.shift };
			for (auto& n : piece.nodes) {
				const Vec3 raw = geom::RecordFacing(n.recordRot);
				const Vec3 fromMid = piece.pose.r.Transposed() * (piece.pose(n.local) - mid);
				n.facing = count ? geom::OrientFacing(raw, fromMid) : raw;
				n.world = nodePose(n.local);
				n.worldFacing = piece.pose.r * n.facing;
			}
			if (piece.boundRadius > 0.0f) {
				const Vec3 c = piece.boundCentre;
				const Vec3 r{ piece.boundRadius, piece.boundRadius, piece.boundRadius };
				lo = { std::min(lo.x, c.x - r.x), std::min(lo.y, c.y - r.y), std::min(lo.z, c.z - r.z) };
				hi = { std::max(hi.x, c.x + r.x), std::max(hi.y, c.y + r.y), std::max(hi.z, c.z + r.z) };
				anyBound = true;
			}
		}
		if (anyBound) {
			a_part.boxMin = lo;
			a_part.boxMax = hi;
			a_part.boundCentre = (lo + hi) * 0.5f;
			a_part.boundRadius = (hi - lo).Length() * 0.5f;
		}
	}
}
