# GodotNext agent guide

GodotNext is a fork of Godot Engine (MIT) that brings full Unreal Engine 5.9 rendering parity to v1 (plan §25). That means NextGI (Lumen-class global illumination), NextGeo (Nanite-class geometry), virtual shadow maps, MegaLights, a path tracer, TSR and full DLSS.

## Where things are

- **The plan:** `docs/godotnext/nextgi-nextgeo-plan.html`. It's the source of truth.
  - §12 and §21: phases and gates.
  - §22: build-first execution and the final test phase (PQ).
  - §23: the test fleet and the UE bar.
  - §24: the Metal-first build order.
  - §25: UE 5.9 as the v1 target, and how 5.9 changes enter the plan.
  - §19: the clean room.
- **The work breakdown:** issues on `Legoless/GodotNext`. The roadmap tracker is #2, the phase epics are its sub-issues, and the final test phase is #224.
- **The build tracker:** `docs/godotnext/tracker/index.html`, the project-manager view of progress.
- **The handoff:** `docs/handoff.md` holds the current state: what is in progress, what to restart, what is ready and what waits on the lead. Read it first when resuming. Machine-specific details are in the git-ignored companion `local/handoff-private.md`.
- **Local working files:** the git-ignored `local/` folder holds pages, exports and machine settings that are not committed, such as the lead-decisions page `local/decisions/index.html` and `local/fleet.env` (the RTX 4080 SUPER machine's SSH host alias and checkout path for `godotnext/testbed/harness/runners/run_remote.sh`).

## Rules

- **Name the repository.** Pass `-R Legoless/GodotNext` to every `gh` command. This checkout's upstream remote is `godotengine/godot`.
- **Build first, test at the end (§22).** During the build, run the PR basics (build, CI and tests, zero validation errors and a smoke render on the phase smoke scene) and use §23.4 for visual parity reviews. Run the formal gates, spikes, timing, quality and soak tests in PQ. Leave "Measured in PQ" boxes unticked.
- **Verify visual parity against UE 5.9 (§23.4).** For each renderer parity review, show matched GodotNext and black-box UE 5.9 frames of the scene and feature under review, with both builds and settings identified. GodotNext before/after captures establish regressions. Mark a result **UE 5.9 parity unverified** when the matching reference is missing. Pre-PQ comparisons provide review evidence.
- **Metal first (§24).** P0 and P1 are built and smoke-tested on the M5 Max. Vulkan/NVIDIA (P2), D3D12 (PD) and DLSS need the RTX 4080 SUPER machine.
- **The clean room (§19):**
  - Never read Unreal Engine source or shaders, UE plugin source (including NVIDIA's UE DLSS plugin), NvRTX, or the DLSS sample and Donut source.
  - Never commit NVIDIA SDK files.
  - UE (5.9 for the comparison, §25) runs as a black-box binary for visual and performance comparisons. UE projects, UE sample content, scene data and renders are never tracked: they live only in the git-ignored `local/` folder, and reusable comparison scripts are tracked in `tools/` with no machine paths.
- **No upstream merges in v1 (§18.1).** The fork stays on its Godot 4.8-beta snapshot. A needed upstream fix is cherry-picked by hand as a normal commit (see `docs/godotnext/fork-maintenance.md`).
- **Tests.** Add tests for new code, and never skip, disable or conditionally skip a test.
- **Landing work.** The lead decided on 2026-11-03: commit finished issue work straight to master with "Closes #N" and push. This deliberately overrides the global "don't commit unless asked" rule, for finished issue work only; when the task is to investigate, review or draft, stop before committing and report. No branches or PRs unless the lead asks. No AI attribution or `Co-Authored-By` lines.
- **One source of truth.** A plan change is carried to the issues and the tracker in the same change set. After work lands, refresh the tracker snapshot.
- **The tracker** shows no timing estimates.
- **Keep the handoff current.** Update `docs/handoff.md` (and `local/handoff-private.md`) whenever work stops and after each landing, in the same change set as the landing or the tracker refresh. It must stay public-safe: no local paths, hosts, IPs, VM names or account names.

## Skills

Project skills live in `.agents/skills/`. Claude Code reads the same folder through `.claude/skills`.

| Skill | Use it to |
|---|---|
| [godotnext-implement-issue](.agents/skills/godotnext-implement-issue/SKILL.md) | Pick a ready issue, build it Metal-first, pass the PR basics and land it on master |
| [godotnext-update-tracker](.agents/skills/godotnext-update-tracker/SKILL.md) | Refresh the tracker data after progress, or change the tracker page |
| [godotnext-plan-revision](.agents/skills/godotnext-plan-revision/SKILL.md) | Turn a lead decision into a new plan version and carry it to the issues and the tracker |
| [godotnext-issues](.agents/skills/godotnext-issues/SKILL.md) | Create, link, move and bulk-edit issues with the project's conventions and helper script |
| [godotnext-fleet](.agents/skills/godotnext-fleet/SKILL.md) | Use the test hardware (Apple M5 Max, RTX 4080 SUPER, RTX 5090, a GPU-less Linux VM) and check HTML pages in headless Chrome |

For Godot's own engine conventions (code style, tests, docs), follow `CONTRIBUTING.md` and the existing code.
