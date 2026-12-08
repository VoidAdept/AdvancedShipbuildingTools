#pragma once
// =====================================================================================================
// Runtime.h -- the game-thread half of the mod (see Runtime.cpp for how it works)
// =====================================================================================================
//
// The Runtime owns everything that touches the game's objects:
//   * whether the ship builder is open, and which screen it is on;
//   * finding the ship's parts and how they are joined;
//   * turning and shifting parts, and keeping them that way while the builder rebuilds them;
//   * a plain-data FrameSnapshot of all this for the overlay, which runs on the render thread.
// The overlay and the input hooks never touch game objects; they send Commands, which Tick() carries
// out on the game thread.

#include "core/Camera.h"
#include "core/Math.h"
#include "core/Panel.h"
#include "core/Profiler.h"
#include "game/CoSave.h"
#include "game/ShipModel.h"
#include "probe/GraphScan.h"

namespace sac
{
	struct Settings;

	// How a turn is written to the game (debug setting; the default writes both).
	enum class ApplyMode : std::uint8_t
	{
		kLocal3D = 0,         // write the part's 3D local rotation only
		kLocal3DAndRef = 1,   // also write the reference's angle (world Euler, radians)
		kRefOnly = 2,         // write only the reference's angle (does the engine push it to 3D?)
		kCount
	};

	[[nodiscard]] constexpr std::string_view ToString(ApplyMode m) noexcept
	{
		switch (m) {
		case ApplyMode::kLocal3D:
			return "3D only";
		case ApplyMode::kLocal3DAndRef:
			return "3D + ref angle";
		case ApplyMode::kRefOnly:
			return "ref angle only";
		default:
			return "?";
		}
	}

	// What the overlay needs to know about the selected part to draw its rings, panel and nodes.
	struct TargetView
	{
		bool        valid{ false };
		std::uint32_t formID{ 0 };
		std::string label;
		Vec3        center;
		float       radius{ 1.0f };
		Mat3        parentWorld;
		Mat3        originalLocal;
		PanelState  panel;
		Vec3        offset;  // shift of the model, ship axes, metres
		float       scale{ 1.0f };  // the part's scale
		bool        scaleLocked{ false };  // a part with an interior, and scaling those is off: the scale window is greyed
		bool        hasPivot{ false };
		Vec3        pivot;      // the point the model turns about, as it is now
		std::string pivotHow;   // "joint", "centre", "origin", "node"
		int         pivotNodeCount{ 0 };  // attachment nodes of the part that can be the pivot
		std::string pivotNodeName;        // the one in use ("Auto": the joint it hangs on)
		// the part's attachment nodes (same order as for the pivot): where each is and which way it faces
		struct NodeView
		{
			Vec3        pos;
			Vec3        dir;      // unit, ship space
			bool        turned{ false };  // pointed another way by the player
			AxisAngles  angles;   // that turn, degrees about the part's axes
			std::string name;
			Mat3        frame;    // its piece's rotation (part axes to ship)
			Vec3        axis;     // the way it faces unturned, in part axes
		};
		std::vector<NodeView> nodes;
	};

	// Debug overlay: a numbered marker on each part found.
	struct CandidateMarker
	{
		Vec3 position;
		int  index{ 0 };
	};

	// One row of the right-click list.
	struct PickItem
	{
		std::uint32_t formID{ 0 };
		std::string   label;
		bool          selected{ false };
	};

	// Everything the overlay draws for one frame, copied out by Runtime::Publish (game thread) and read by
	// the overlay (render thread). Plain data only: no pointers into the game.
	struct FrameSnapshot
	{
		std::vector<PickItem> pickList;  // modules under the cursor at the last right-click, nearest first
		int                   pickListSerial{ 0 };
		Vec2                  pickListAt;
		float                 floorStepGame{ 0.0f };  // the builder's own R/F height step as measured (0 = not yet)
		// a part picked from the list: click it for the builder (where it is frontmost), so the builder selects it too
		int                   synthClickSerial{ 0 };
		Vec2                  synthClickAt;
		bool           builderOpen{ false };
		bool           otherMenuOpen{ false };  // a menu over the builder (confirmation, flight check...)
		std::string    builderMenu;
		CameraSnapshot camera;
		int            cameraSource{ 0 };
		int            cameraCount{ 1 };
		TargetView     target;

		// debug overlay information
		int                          candidateIndex{ -1 };
		int                          candidateCount{ 0 };
		std::vector<CandidateMarker> candidates;
		std::vector<Vec3>            nodeMismatches;  // nodes where the snap code and the model disagree (diagnostics)
		ApplyMode                    applyMode{ ApplyMode::kLocal3D };
		bool                         sticky{ false };
		int                          overwriteCount{ 0 };
		std::string                  lastEvent;
	};

	// What the overlay can ask the game thread to do.
	enum class CommandType : std::uint8_t
	{
		kSetPanel,        // panel: new angles / step / space for the current target
		kPrevCandidate,
		kNextCandidate,
		kPickNearest,     // cursor/display
		kDump,
		kCycleCamera,
		kCycleApplyMode,
		kToggleSticky,
		kClick,           // the builder received a left click at cursor/display (part selection)
		kSetOffset,       // offset: new shift of the current target's model (its nodes stay put)
		kDeselect,        // the builder dropped its selection (Tab): drop ours too
		kSetNodeTurn,     // node / nodeAngles: point one attachment node of the selected part another way
		kListUnderCursor, // cursor/display: list every module under the cursor (right-click menu)
		kSelectFormID,    // formID: control this module (picked from that list)
		kPickHover,       // formID: the list row under the cursor (0: none) -- its part highlighted strongest
		kPickClose,       // the list closed: its highlights come off
		kSetScale,        // value: the selected part's scale (its pieces, their places and their 3D, about its origin)
	};

	// One request from the overlay; only the fields its type needs are filled in.
	struct Command
	{
		CommandType type{ CommandType::kSetPanel };
		PanelState  panel;
		Vec2        cursor;
		Vec2        display;
		Vec3        offset;
		int         node{ -1 };
		AxisAngles  nodeAngles;
		std::uint32_t formID{ 0 };
		Vec2          avoidMin, avoidMax;  // kSelectFormID: screen area the click must not land in (the list)
		float         value{ 1.0f };       // kSetScale: the scale
	};

	class Runtime
	{
	public:
		static Runtime& Get() noexcept;

		// Called at SFSE kPostDataLoad.
		void Install();

		void Enqueue(const Command& a_command);
		// From the game's load events (any thread): a reference's 3D was loaded; the home ship's or a scaled
		// piece's means the scaled parts are checked.
		void NoteShipLoad(std::uint32_t a_formID) noexcept
		{
			bool ours = a_formID == _homeShipID.load(std::memory_order_relaxed);
			if (!ours) {
				std::scoped_lock lock(_liveIDsLock);
				ours = _liveIDs.contains(a_formID);
			}
			if (ours) {
				_liveLoadSeenMs.store(::GetTickCount64());  // the same clock as NowMs
			}
		}

		[[nodiscard]] FrameSnapshot Snapshot() const;

		// Cheap check for the input hook (any thread).
		[[nodiscard]] bool BuilderOpen() const noexcept { return _builderOpen.load(std::memory_order_acquire); }

		// Game thread: once per frame.
		void Tick();

		// Menu open/close notifications. These arrive on several engine threads, so they are only
		// queued here and handled by Tick() on the game thread.
		void OnMenuEvent(std::string_view a_menu, bool a_opening);

		// Input thread: a left-button press or release that the builder received.
		void NoteMouseEdge() noexcept { _mouseEdgeMs.store(::GetTickCount64(), std::memory_order_release); }

	private:
		Runtime() = default;

		// One ship part as found. Normally a group of references (a root and its pieces); in the fallback
		// mode where the working cells cannot be found, a single named 3D node instead (isNode).
		struct Candidate
		{
			std::uintptr_t address{ 0 };
			std::uint32_t  formID{ 0 };
			std::string    label;
			int            depth{ 0 };
			bool           isNode{ false };
			float          radius{ 0.0f };
			std::uint32_t  partID{ 0 };     // blueprint Part ID (ExtraBlueprintPartOriginData)
			bool           hasPartID{ false };
			// A module is a group: its top parent (address, usually the origin marker), every piece
			// under it, and its main SMOD_ model (bounds, name, overwrite check).
			std::uintptr_t              primary{ 0 };
			std::vector<std::uintptr_t> pieces;  // all references of the module, root included
			std::vector<std::uintptr_t> models;  // the SMOD_ references among them (for picking)
		};

		// One piece of a captured module: its original placement (what turns are computed from) and what the
		// mod last wrote on it (to tell when the builder has reset it).
		struct Piece
		{
			std::uintptr_t address{ 0 };
			std::uint32_t  formID{ 0 };
			std::uint32_t  baseID{ 0 };  // its base object (to recognise the piece when the builder remakes it)
			Vec3           position;     // reference data, ship space
			Vec3           angle;        // radians
			bool           has3D{ false };
			Mat3           worldRotate;  // 3D, as captured
			Vec3           worldTranslate;
			// what the mod wrote, to tell later whether the builder has reset this piece
			bool           applied{ false };
			Vec3           rotPosition;
			Vec3           rotAngle;
			Mat3           rotWorldRotate;
			Vec3           rotWorldTranslate;
			bool           claimed{ false };  // while recapturing: already matched to a remade piece
			std::uint16_t  scale100{ 100 };   // the reference's own scale (percent) as the builder made it
			float          localScale{ 1.0f };  // its 3D's own scale as the builder made it
			bool           effect{ false };     // an effect (engine flames...): moves with the scale, keeps its size
		};

		// A module the mod has taken control of: the selection, and every entry of the registry (turned,
		// shifted, following another, or with turned nodes). Holds the captured originals and the settings.
		struct Target
		{
			std::uintptr_t ref{ 0 };     // reference or node address
			std::uint32_t  formID{ 0 };  // 0 for nodes
			bool           isNode{ false };
			std::string    label;
			bool           captured{ false };
			Mat3           originalLocal;
			Vec3           originalAngle;  // radians, as stored on the reference
			Mat3           expectedLocal;  // what we last wrote
			bool           applied{ false };
			PanelState     panel;
			std::uint64_t  appliedAtMs{ 0 };
			std::uint32_t  partID{ 0 };
			bool           hasPartID{ false };
			// whole-module rotation
			std::uintptr_t     primary{ 0 };
			std::uint32_t      primaryBaseID{ 0 };
			std::vector<Piece> pieces;
			Vec3               pivot;       // the root's position: the module rotates about its origin
			Mat3               rootAngle;   // engine matrix of the root's original angle (local axes)
			Vec3               primaryNewAngle;
			bool               present{ true };  // false while the module is gone (removed, undone)
			bool               inferred{ false };  // rotation found already on the module (an earlier session)
			std::size_t        remadeTurned{ 0 };  // pieces the builder remade still turned (counted for the log)
			std::size_t        redrawn{ 0 };       // still turned, but the 3D was redrawn: write it again
			AxisAngles         inferredAngles;
			bool               pivotAtOrigin{ false };  // turns about its origin (no hinge node known)
			// A module attached further out than a turned one when it was turned follows that turn
			// (followKey names the turned module). The builder may hold it already turned (it was
			// snapped on natively after an earlier turn): baked is that turn, original -> held.
			std::string followKey;
			// Who it follows, by registry entry: followKey holds a position for parts placed this session,
			// which an undo or redo of a move changes; the entry's own ID does not change.
			std::uint64_t uid{ 0 };        // this entry, for the session (0: not in the registry yet)
			std::uint64_t followUid{ 0 };  // the entry it follows (0: by followKey, or none)
			// every place the builder has held its root this session: an undo or redo of a move puts it back
			// at one of them (how a part with no Part ID yet is found again)
			std::vector<Vec3> heldAt;
			bool                     neighborsKnown{ false };  // modules next to it when it was first turned
			std::vector<std::string> neighborsAtTurn;
			Mat3        bakedR = Mat3::Identity();
			Vec3        bakedT;
			Vec3        offset;  // the model is shifted by this (ship axes); its attachment nodes are not
			float       scale{ 1.0f };  // the part's size: its pieces, their places about the pivot, and their 3D
			bool        hasInterior{ false };  // a hab, cockpit, bay or docker (by name): scaled only if allowed
			Vec3        centreRel;  // with the pivot on the part's centre: that centre from pivot, original layout
			Vec3        nodePivotRel;  // with the pivot on a chosen node: that node from pivot, original layout
			// attachment nodes the player has pointed another way (about the part's own axes)
			struct NodeTurn
			{
				std::uint32_t piece{ 0 };  // piece form ID
				std::uint32_t node{ 0 };   // node ID on its template
				AxisAngles    angles;
				std::uint32_t pieceBase{ 0 };  // the piece's base form (survives the builder making new references)
				Vec3          pieceLocal;      // where the piece sits in the module's frame (tells identical pieces apart)
				bool          hasLocal{ false };
			};
			std::vector<NodeTurn> nodeTurns;
			// The joint it turns on, fixed when the turn begins (relative to pivot, original layout): links
			// the turn pulls apart must not move the hinge part-way through.
			mutable bool hingeKnown{ false };
			mutable Vec3 hingeRel;
			[[nodiscard]] bool Scaled() const noexcept { return std::fabs(scale - 1.0f) > 1e-4f; }
			[[nodiscard]] bool Baked() const noexcept { return bakedR.MaxAbsDiff(Mat3::Identity()) > 1e-6f || bakedT.Length() > 1e-5f; }
		};

		void ProcessMenuEvents();
		void HandleBuilderOpened(const std::string& a_menu);
		void HandleBuilderClosed(const std::string& a_menu);
		void TickBuilder(const Settings& a_settings, core::Profiler* a_prof);
		void ProcessCommands();
		void RefreshCamera();
		void RefreshTarget();
		void ScanBuilder(bool a_verbose, bool a_deep = false, bool a_sliced = false);
		void ContinueScan();
		void FinishScanBuilder(probe::ScanResult a_result, bool a_verbose, std::size_t a_camerasBefore, std::uintptr_t a_root);
		int  _cameraRetries{ 0 };
		void ScanCameras();
		// Ship parts: SMOD_* nodes under the builder's own scene root ("Spaceship Editor").
		void FindSceneRoot(const std::vector<std::uintptr_t>& a_nodes);
		void CollectParts(bool a_verbose);
		// Ship parts as references: the builder keeps each part as a reference in a cell, with its
		// blueprint Part ID. Cells whose references are shown under the builder scene root are the
		// editor's working copy; added and removed parts appear and disappear there.
		void ScanCells(const std::vector<std::uintptr_t>& a_cells, const std::vector<std::uintptr_t>& a_refs, bool a_verbose);
		bool CollectCellParts(bool a_verbose);
		// The home ship's saved blueprint cells (what Save & Exit wrote), compared with the
		// rotations applied this session.
		void DumpHomeBlueprint(std::string_view a_why);

		// Rotation registry. The builder never learns about a rotation (its snap points and module
		// data stay as they were), so whenever it rebuilds or resets a module -- moving it,
		// reconnecting, undo, redo -- the rotation is put back on the module's new state.
		[[nodiscard]] int FindModule(const Target& a_t) const;
		std::size_t       CaptureModule(Target& a_t, const Candidate& a_c, bool a_keepOriginals);
		std::size_t       ApplyModule(Target& a_t, ApplyMode a_mode);
		void              MaintainRotations();
		void              RememberRotation(const Target& a_t);
		// A turned part swapped for its next variant (Z): the builder puts the variant in its place at the
		// same angle; the mod takes the turn over to it, or its nodes and its neighbour's stop matching.
		void              AdoptVariants();
		struct PendingVariant
		{
			std::uint32_t oldFormID{ 0 };
			std::string   oldLabel;
			Vec3          rootAt;     // the old part's root marker, as the builder last had it
			std::uint64_t until{ 0 };
		};
		std::vector<PendingVariant> _pendingVariants;
		// Groups the working cell's references into modules (top parent + pieces).
		void BuildModules(const std::vector<std::uintptr_t>& a_refs, std::vector<Candidate>& a_out, bool a_verbose);
		void ReconcileWithTable(const std::vector<std::uintptr_t>& a_refs, std::vector<Candidate>& a_parts);
		[[nodiscard]] std::size_t TableSize() const;
		bool                      BuilderRebuilding();
		// Looks for the editor's own record of each module (what Save & Exit writes from).
		void FindEditorModel();
		// Measurement for hinge rotation: each module's snap template (attachment nodes) and its
		// per-instance snap data and links, logged once per builder session.
		void LogSnapData();
		bool _snapLogged{ false };

		// ---- Hinges ----
		// Each module's attachment nodes come from its snap template (position + rotation per node
		// ID); its connections from ExtraSnapLinks on its main model ({other reference, my node,
		// their node}). The ship becomes a tree rooted at the cockpit: a module's hinge is the node
		// joining it to its parent, and turning it carries everything further out.
		struct SnapNode
		{
			Vec3           position;  // on the module, relative to its main model
			Vec3           rotation;  // degrees
			std::uintptr_t record{ 0 };  // the template's node record (measurement)
		};
		struct GraphNode
		{
			std::uint32_t              parent{ 0 };      // root form ID of the parent module (0: none)
			std::uint32_t              myNode{ 0 };      // node on this module that joins the parent
			bool                       hasHinge{ false };
			std::uint32_t              hingeModule{ 0 };  // module whose piece carries the hinge node (this or the parent)
			std::uint32_t              hingePiece{ 0 };   // that piece's form ID
			std::uintptr_t             hingePieceAddr{ 0 };
			Vec3                       hingeLocal;        // node position relative to that piece
			const char*                hingeHow{ "" };
			std::vector<std::uint32_t> children;
			std::size_t                links{ 0 };
			int                        cockpit{ 0 };      // pieces named like a cockpit
		};
		std::unordered_map<std::uintptr_t, std::unordered_map<std::uint32_t, SnapNode>> _templateNodes;
		// The builder's own table of parts and the nodes its snap search uses on each (a template also
		// lists nodes a part does not use, such as those of its other flips): found once per session.
		std::uintptr_t                                                    _snapModules{ 0 };  // holds the table at +0xA30
		int                                                               _snapModuleTries{ 0 };
		std::uint64_t                                                     _snapModuleScanMs{ 0 };
		std::unordered_map<std::uint32_t, std::unordered_set<std::uint32_t>> _activeNodes;     // piece form ID -> node IDs
		std::unordered_map<std::uint32_t, std::uint32_t>                  _handleForm;      // reference handle -> form ID
		bool                                                              _activeLogged{ false };
		void                                                              FindSnapModules();
		void                                                              ReadActiveNodes();
		[[nodiscard]] bool IsActiveNode(std::uint32_t a_pieceFormID, std::uint32_t a_node) const;
		std::unordered_map<std::uint32_t, GraphNode> _graph;  // by module root form ID
		// A group picked up together (several parts in the builder's selection): turned as one piece about
		// the joint of its top part (the leader, selected); the group's other tops follow it.
		std::uint32_t                                _groupLeader{ 0 };
		std::vector<std::uint32_t>                   _groupTops;     // the group's other parts (follow the leader)
		std::vector<std::uint32_t>                   _groupMembers;  // every part of the group
		std::size_t                                  _groupSize{ 0 };
		std::unordered_map<std::uint32_t, std::vector<std::uint32_t>> _adj;  // connections, by module root form ID
		struct NodeLink
		{
			std::uint32_t from, fromPiece, to, toPiece, mine, theirs;
		};
		std::vector<NodeLink> _nodeLinks;  // the links that meet (stale ones dropped), from the last graph build
		std::vector<NodeLink> _rawLinks;   // every link the game records, stale or not
		struct MoveTrack
		{
			Vec3          pos;
			std::uint64_t movedMs{ 0 };  // when the builder last moved it (0: not since it was seen)
		};
		std::unordered_map<std::uint32_t, MoveTrack> _moveTrack;  // by module root form ID
		void TrackMoves();
		[[nodiscard]] std::string ModuleKey(std::uint32_t a_rootFormID) const;
		std::uint32_t                                _graphRoot{ 0 };
		bool                                         _solveDirty{ false };
		std::uint64_t                                _graphSignature{ 0 };
		std::uint64_t                                _graphQuietSig{ 0 };   // parts and nodes in use at the last link read
		std::uint64_t                                _graphActivity{ 0 };   // snap activity count then
		std::uint64_t                                _graphReadMs{ 0 };
		bool                                         _graphSettled{ false };  // that read came after things went quiet
		std::uint64_t                                _lastGraphMs{ 0 };
		int                                          _upkeepPhase{ 0 };  // which phase of the once-a-second upkeep runs next (0: none)
		core::Profiler                               _prof;               // stage timings (diagnostics)
		std::uint64_t                                _profReportMs{ 0 };
		std::unordered_map<std::uint32_t, int>       _cockpitScore;  // by module root form ID
		bool                                         _graphReported{ false };
		bool                                         _hadModules{ false };
		// What the game cannot keep for a module (its shift; nodes pointed another way) lives in the
		// per-save store (CoSave.h): this session's record of the ship being edited.
		std::uint64_t                     _shipUid{ 0 };
		bool                              _shipResolved{ false };
		std::uint32_t                     _shipBase{ 0 };
		std::uint32_t                     _shipRef{ 0 };
		std::vector<cosave::ModuleRec>    _restoreFrom;  // the state that matches the ship the builder loaded
		std::vector<cosave::ModuleRec>    _restoreAlt;   // the other one (a part whose pose only it matches)
		std::vector<cosave::ModuleRec>    _openState;    // each part as it was when first seen this session
		std::unordered_set<std::uint32_t> _shiftTried;   // candidates already matched against the record
		std::uint64_t                     _lastSyncMs{ 0 };
		std::size_t                       _resolveCount{ 0 };  // candidates last time (resolve once the list has settled)
		void                              ResolveShip();
		// Part scale on the ship itself (outside the builder). The game builds the ship from its blueprint
		// at each part's own size and does not keep a scale, so every scaled part's pieces are found on the
		// live ship (through the blueprint's Part IDs) and scaled about the part's origin, then switched off
		// and on: that rebuilds their 3D and collision at the new size.
		void                              ApplyLiveScales(const char* a_why);
		void                              CheckLiveScales();
		std::array<std::uint64_t, 3>      _liveScaleAt{};            // after the builder closes, or a load
		std::atomic<std::uint64_t>        _liveLoadSeenMs{ 0 };      // the ship or a cell loaded (NoteShipLoad)
		std::atomic<std::uint32_t>        _homeShipID{ 0 };
		std::mutex                        _liveIDsLock;
		std::unordered_set<std::uint32_t> _liveIDs;  // the scaled live pieces' form IDs (for NoteShipLoad)
		std::uint32_t                     _liveGeneration{ 0 };      // the co-save store's, when last applied
		std::uintptr_t                    _liveCell{ 0 };            // the ship's cell, when last applied
		std::vector<std::pair<std::uint32_t, std::uint16_t>> _liveScaled;  // live pieces scaled: form ID, scale written
		std::vector<std::uint32_t>        _liveReenable;             // switched off, to switch on next frame
		std::uint64_t                     _liveReenableAt{ 0 };
		bool                              RestoreShifts();
		void                              SyncCoSave(std::string_view a_why);
		void                              UpdateNodeUse();
		std::string                       _markersDumped;  // measurement: the turned part whose 3D was last listed
		void                              DumpMarkers();  // which nodes of turned / shifted parts are taken now
		std::optional<cosave::ModuleRec>  LiveModule(const Candidate& a_c) const;

		void BuildSnapGraph();

		// ---- Ship model ----
		// Every part, piece and attachment node, with where each is and which way it faces, rebuilt
		// from the game every update (see ShipModel.h). Diagnostics compare it with what the game's
		// snap code and renderer see for the same nodes.
		model::Ship                                          _model;
		std::unordered_map<std::uint32_t, int>               _pieceTableIndex;  // piece form ID -> entry in the builder's part table
		std::unordered_map<std::uint32_t, Vec3>              _offset3DSeen;     // piece form ID -> its 3D offset when first seen
		std::map<std::string, std::string>                   _modelIssues;      // what the last check found, by node/piece
		std::string                                          _modelSummary;
		void BuildModel();
		void CheckModel();
		void DumpModel(std::string_view a_why) const;
		void KeepModelsAtHeight();
		// Measurement (diagnostics only): the selected part's entry in the builder's part table, logged
		// in full when first seen and then whenever bytes change, with floats that match the part's
		// reference or 3D position or angle marked: where the builder keeps a part's placement.
		std::uint32_t                    _entryWatchFor{ 0 };
		std::uintptr_t                   _entryWatchAt{ 0 };
		std::uint64_t                    _entryWatchMs{ 0 };
		std::vector<std::uint8_t>        _entryPrev;
		int                              _entryLogs{ 0 };
		std::string                      _entryAdjacency;
		void WatchPartEntry();
		bool AdoptLateAttachments();  // parts snapped on (as if straight) after a turn follow it
		// The right-click list's parts highlighted in their rows' colours (the game's own object highlight)
		struct Tinted
		{
			std::uint32_t               formID{ 0 };
			std::size_t                 colour{ 0 };
			std::vector<std::uintptr_t> pieces;
		};
		std::vector<Tinted> _tinted;
		int                 _synthClickSerial{ 0 };
		Vec2                _synthClickAt;
		// where on screen a click selects this module (it is frontmost there), avoiding a_avoid
		[[nodiscard]] std::optional<Vec2> ClickPointFor(const Candidate& a_c, Vec2 a_display, Vec2 a_avoidMin, Vec2 a_avoidMax) const;
		std::uint32_t       _tintHover{ 0 };
		void                ApplyTints();
		void                ClearTints();
		// The builder's mode (SpaceshipEditorMenu +0x1150): 1 building, 3 the add-part list open
		// (vanilla or StarUI). The controls are hidden while the list is open.
		void ReadBuilderMode();
		std::uint32_t                                                  _builderMode{ 0 };
		bool                                                           _builderModeKnown{ false };
		bool                                                           _builderModeSeenEditing{ false };
		bool                                                           _firstScanEditing{ false };  // the first builder scan ran in editing mode (not ship selection)
		std::uint64_t                                                  _builderModeAt{ 0 };
		int                                                            _hoverDisagree{ 0 };
		int                                                            _hingeLogs{ 0 };
		std::unordered_set<std::uintptr_t>                             _badHoverSlots;
		std::unordered_map<std::uint32_t, std::unordered_set<std::uint32_t>> _usedNodes;  // primary's linked nodes, by module
		// ExtraStartingPosition: every piece keeps a second copy of its placement there. Its angle
		// field is located by matching pieces that are already turned; once found, turns are
		// written to it as well (test: does the builder snap/rebuild from it?).
		std::int32_t _spAngleOffset{ -1 };
		bool         _spAngleDegrees{ false };
		const std::unordered_map<std::uint32_t, SnapNode>& NodesOf(std::uintptr_t a_modelRef);
		// Rotation part of everything above a module, and its hinge point in the module's original layout.
		struct Affine
		{
			Mat3 r = Mat3::Identity();
			Vec3 t;
			[[nodiscard]] Vec3 operator()(Vec3 a_p) const { return r * a_p + t; }
		};
		[[nodiscard]] Vec3   OriginalHinge(const Target& a_t) const;
		[[nodiscard]] Vec3   GraphHinge(const Target& a_t) const;
		void                 FixInferredHinge(Target& a_t);
		[[nodiscard]] Mat3   OwnTurn(const Target& a_t, const Mat3& a_above) const;
		[[nodiscard]] Affine ChainFor(std::uint32_t a_rootFormID, bool a_includeSelf) const;
		[[nodiscard]] const Target* RegistryByKey(const std::string& a_key) const;
		// The entry a follower follows (by ID, else by key); null if it is gone or follows nothing.
		[[nodiscard]] const Target* Leader(const Target& a_t) const;
		std::uint64_t               _nextUid{ 1 };
		[[nodiscard]] Target*       RegistryFind(std::uint32_t a_rootFormID);
		[[nodiscard]] const Target* RegistryFind(std::uint32_t a_rootFormID) const;
		void        Solve();
		std::size_t ApplyTransform(Target& a_t, const Affine& a_f, ApplyMode a_mode);
		bool        KeepTurnedInPlace(const std::vector<std::pair<std::uint32_t, Affine>>& a_before);
		[[nodiscard]] std::vector<std::pair<std::uint32_t, Affine>> TurnedPlacements() const;

		// Following the builder's selection. The builder's selection list is read through the snap patches
		// (FollowBuilderSelection); otherwise a click selects the part under the cursor (OnClick), preferring
		// the builder's own "part under the cursor" field once it has been learned. The research code that
		// watches the builder's objects for those fields is kept (BuildWatch, WatchSelection, ConsiderSlot).
		[[nodiscard]] std::uintptr_t PickModuleAt(Vec2 a_cursor, Vec2 a_display) const;
		// every module whose models the cursor ray passes through: (where it enters, module address), nearest first
		[[nodiscard]] std::vector<std::pair<float, std::uintptr_t>> ModulesAt(Vec2 a_cursor, Vec2 a_display) const;
		// a model's pieces of geometry (leaf shapes; markers and empty nodes left out): world bound spheres
		[[nodiscard]] std::vector<std::pair<Vec3, float>> GeometryOf(std::uintptr_t a_model, std::size_t a_max) const;
		std::vector<PickItem> _pickList;
		// the name each module goes by in the builder (its form's full name), by module root form ID
		std::unordered_map<std::uint32_t, std::string> _moduleNames;
		std::unordered_set<std::uint32_t>             _moduleNameFinal;  // found from the game (not guessed from the model)
		[[nodiscard]] std::string                     ModuleName(const Candidate& a_c);
		std::string                                   ComputeModuleName(const Candidate& a_c);
		void                                          RefreshModuleNames();
		int                   _pickListSerial{ 0 };
		Vec2                  _pickListAt;
		[[nodiscard]] std::uintptr_t ModuleFromValue(std::uintptr_t a_value) const;
		// Also accepts any 3D object inside a module (climbs to the module's node).
		[[nodiscard]] std::uintptr_t ModuleFromAny(std::uint64_t a_value) const;
		void                         SelectModule(std::uintptr_t a_ref, std::string_view a_why);
		void                         OnClick(Vec2 a_cursor, Vec2 a_display);
		void                         BuildWatch();
		void                         WatchSelection();
		void AddCamera(std::uintptr_t a_address, std::string a_origin);
		void SelectCandidate(int a_index);
		void ApplyToTarget();
		void RestoreTarget();
		void Publish();

		[[nodiscard]] RE::TESObjectREFR* TargetRef() const;
		// The 3D object being rotated: the node itself, or the reference's 3D. a_ref is set for references.
		[[nodiscard]] RE::NiAVObject* TargetObject(RE::TESObjectREFR** a_ref = nullptr) const;
		[[nodiscard]] bool                CandidateAlive(const Candidate& a_c) const;
		[[nodiscard]] std::optional<Vec3> CandidatePosition(const Candidate& a_c) const;
		[[nodiscard]] bool               IsRestricted(RE::TESObjectREFR* a_ref) const;
		[[nodiscard]] bool               HasInterior(RE::TESObjectREFR* a_ref) const;
		void                             Note(std::string a_text);

		struct MenuEvent
		{
			std::string name;
			bool        opening{ false };
		};
		std::mutex             _menuLock;
		std::vector<MenuEvent> _menuEvents;
		std::vector<std::string> _overMenus;  // menus opened over the builder and still open
		// The selected part's attachment nodes in a fixed order (fore, aft, port, starboard, top,
		// bottom, middle; then by node ID), for picking one as the pivot.
		struct PivotNode
		{
			Vec3           rel;  // from the part's pivot (its origin), original layout
			int            dir{ 6 };
			std::uint32_t  id{ 0 };
			std::uint32_t  pieceFormID{ 0 };
			std::uintptr_t piece{ 0 };
			Vec3           local;  // on its piece
			Vec3           axis;   // the way it faces, in its piece's frame (zero: in the middle)
		};
		std::vector<PivotNode>          _pivotNodes;
		std::uint32_t                   _pivotNodesFor{ 0 };
		std::uint64_t                   _pivotNodesMs{ 0 };
		const std::vector<PivotNode>&   PivotNodes();
		[[nodiscard]] std::string       PivotNodeName(int a_index);
		std::uint64_t            _emptyClickMs{ 0 };  // last click on empty space (double-click deselects)

		mutable std::mutex   _commandLock;
		std::vector<Command> _commands;

		mutable std::mutex _snapshotLock;
		FrameSnapshot      _snapshot;

		std::atomic<bool> _builderOpen{ false };
		bool              _publishedOpen{ false };

		// game-thread state
		std::string                 _builderMenu;
		std::uint64_t               _openedAtMs{ 0 };
		bool                        _autoScanned{ false };
		bool                        _autoDumped{ false };
		std::uintptr_t              _sceneRoot{ 0 };
		std::uint64_t               _lastPartsMs{ 0 };
		std::vector<Candidate>      _candidates;
		struct CameraEntry
		{
			std::uintptr_t address{ 0 };
			std::string    origin;
		};
		std::vector<CameraEntry>    _cameras;  // NiCamera objects found by RTTI scan
		int                         _cameraSource{ 0 };
		CameraSnapshot              _camera;
		int                         _candidateIndex{ -1 };
		Target                      _target;
		ApplyMode                   _applyMode{ ApplyMode::kLocal3DAndRef };
		bool                        _sticky{ false };
		int                         _overwrites{ 0 };
		int                         _step{ 5 };
		Space                       _space{ Space::kShip };
		std::string                 _lastEvent;

		std::vector<std::uintptr_t> _workCells;
		std::uint64_t               _partsSignature{ 0 };
		std::uint64_t               _lastCellScanMs{ 0 };
		int                         _cellRetries{ 0 };
		std::array<std::uint64_t, 2> _blueprintDumpAt{};  // after the builder closes
		struct RotationRecord
		{
			std::uint32_t formID{ 0 };
			std::uint32_t partID{ 0 };
			bool          hasPartID{ false };
			std::string   label;
			Vec3          angle;  // radians: the module's main model, as written
			std::uint32_t baseID{ 0 };  // base form of the main model (to find it in the saved blueprint)
		};
		std::vector<RotationRecord> _rotations;
		// measurement: every part's main model where the builder last had it, to compare with the saved ship
		struct ModelAt
		{
			std::uint32_t base{ 0 };
			Vec3          pos;
			Vec3          angle;
			std::string   label;
		};
		std::vector<ModelAt> _modelsAt;

		// module identity: ref address, its 3D node address and form ID -> ref address
		std::unordered_map<std::uintptr_t, std::uintptr_t> _modulePtr;
		std::unordered_map<std::uint32_t, std::uintptr_t>  _moduleID;
		std::unordered_map<std::uint32_t, std::uintptr_t>  _modulePart;  // blueprint Part ID -> module
		struct WatchBlock
		{
			std::uintptr_t             address{ 0 };
			std::size_t                size{ 0 };
			std::string                label;
			std::vector<std::uint64_t> prev;
		};
		std::vector<WatchBlock> _watch;
		std::uint64_t           _watchBuiltMs{ 0 };
		struct SlotStat
		{
			std::string    label;
			int            clickChanges{ 0 };  // changed to a module shortly after a click
			int            pickMatches{ 0 };   // ...and that module was the one under the cursor
			int            outsideChanges{ 0 };  // changed with no click (hover): not the selection
			std::uint64_t  lastChangeMs{ 0 };
			int            hoverMatches{ 0 };  // at click time it held the module under the cursor
			int            hoverMisses{ 0 };
			bool           partID{ false };    // 32-bit Part ID
			std::uint32_t  moduleFormID{ 0 };
			bool           pickChecked{ true };
			std::uintptr_t lastModule{ 0 };
			std::ptrdiff_t indirect{ -1 };     // value points at a block holding the module at this offset
			bool           formID{ false };    // 32-bit form ID rather than a pointer
		};
		std::unordered_map<std::uintptr_t, SlotStat> _slots;
		bool ConsiderSlot(std::uintptr_t a_slot, SlotStat& a_stat);  // adopts it as the selection field if proven
		std::uintptr_t _selectionSlot{ 0 };
		std::uintptr_t _hoverSlot{ 0 };  // the builder's "module under the cursor" (exact mesh picking)
		SlotStat       _hover;
		SlotStat       _selection;
		std::uintptr_t _selectedModule{ 0 };
		bool             _builderSelectionKnown{ false };
		std::vector<int> _builderSelection;
		void             FollowBuilderSelection();
		std::uint64_t  _lastClickMs{ 0 };
		std::uintptr_t _lastPick{ 0 };
		std::uint64_t  _lastWatchMs{ 0 };
		std::uint64_t  _lastPickMs{ 0 };
		std::atomic<std::uint64_t> _mouseEdgeMs{ 0 };
		std::vector<Target>                       _registry;  // every rotated module
		std::uint64_t                             _lastMaintainMs{ 0 };
		std::vector<Vec3>                         _nodeMismatches;  // from the last model check (debug overlay)
		std::unique_ptr<probe::ScanJob>           _scanJob;  // a builder scan spread over frames (ContinueScan)
		bool                                      _scanVerbose{ false };
		std::size_t                               _scanCamerasBefore{ 0 };
		std::uintptr_t                            _scanRoot{ 0 };
		// The builder's own undo / redo, extended to the mod's changes: for every layout of the ship seen this
		// session, the turns, shifts and turned nodes it had (FollowHistory).
		struct ModuleState
		{
			std::string                   key;  // ModuleKeyFor: survives the builder remaking the part
			PanelState                    panel;
			Vec3                          offset;
			std::vector<Target::NodeTurn> nodeTurns;
			float                         scale{ 1.0f };
		};
		std::unordered_map<std::uint64_t, std::vector<ModuleState>> _history;
		std::deque<std::uint64_t>                 _historyOrder;  // oldest first (capped)
		bool                                      _wasRebuilding{ false };
		bool                                      _restorePending{ false };  // a rebuild ended: put that layout's state back
		std::uint64_t                             _rebuildEndedMs{ 0 };
		[[nodiscard]] std::string                 ModuleKeyFor(const Candidate& a_c) const;
		[[nodiscard]] std::optional<std::uint64_t> LayoutFingerprint() const;
		[[nodiscard]] std::vector<ModuleState>    CurrentModState() const;
		void                                      RestoreModState(const std::vector<ModuleState>& a_state);
		void                                      FollowHistory();
		std::vector<std::uint32_t>                _tableHandles;            // first reference of each part-table entry, 50 ms ago
		std::uint64_t                             _rebuildSettleUntil{ 0 };  // captures wait until then (BuilderRebuilding)
		std::uint64_t                             _rebuildSeenMs{ 0 };
		bool                                      _rebuildWaitingForParts{ false };
	};
}
