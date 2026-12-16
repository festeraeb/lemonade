# Consolidation 2026-12-16

Branch `cesarops/fleet-consolidated-2026-12-16`, built on `cesarops/fleet-all-2026-12-11`
(9cafdb78e, the c4 build 2026.51.0.r3930.fleet20261212). Nothing pushed, installed or deployed.
Candidates were judged by content (`git cherry`, reverse-apply checks, file diffs), not by name.

## Candidates

| Branch | Outcome |
|---|---|
| cesarops/fleet-2026-12-11 | already in (git cherry: all 4 commits `-`; it lacks the burn files the base has) |
| iced-lemcake/2026-12-11 | already in: the Halogen bump is empty on cherry-pick; the launch commit's 11 files (lemonade-burn, lemonade-burn-cuda, nautistrata backends) are all in the base as 4da229e2b + f9cb58a50 |
| iced-lemcake/2026.50.7 | superseded by iced-lemcake/2026-12-11 (same launch commit, already in) |
| cesarops/nexus-mesh-bulk-rebase-20261209 | already in (relay "stream" parse = 8ac658d4c in base) |
| cesarops/3930-arch-headless-rebase-20261209 | already in (headless setup = 0d4298661 in base) |
| cesarops/1221-on-3930-rebase-20261209 | merged by cherry-pick, 4 commits (LAN server list, invite into mesh, membership by node id, explicit-URL test) |
| cesarops/1221-node-key | cherry-picked 4 commits (found server's device key: 3fc6480, e7e600a, bacfd3a, 209d57b); its other 4 are older copies of the rebase picks above (superseded) |
| cesarops/1221-lan-servers | superseded by 1221-on-3930-rebase (its beacon JSON fix is already in) |
| fix/beacon-reuse-and-escape | already in (upstream #4094 plus empty cherry-picks) |
| cesarops/nexus-relay-stream | cherry-picked 1 commit (large upload streamed to the peer); its other 4 (Nagle, in-place bridge, fq send buffer, relay parse) are already in the base with identical SDK patch content |
| cesarops/nexus-netstack-bridge-copy, nexus-netstack-nodelay | superseded by nexus-relay-stream / already in |
| cesarops/nexus-current-2026-11-10 | superseded (relay parse, headless, 1221 all taken from newer rebases) |
| cesarops/nexus-mesh-auto-resend | already in (upstream #4060, 8926c1b70) |
| cesarops/4004-multi-machine | cherry-picked 2 of 13: 80101e0c5 (fall back to automatic when saved GPU absent), eced2199e (say which server the listed GPUs belong to). Upstream #4004 is in the base, so its first 8 commits are superseded; abd7feed5 (system-info per server) superseded by the base's _noteServerChange; 6a6d414db superseded (empty after resolution) |
| cesarops/engine-plugins | cherry-picked 6 commits (review findings, fingerprint, declared models, shrink hook, prepare step, health probe); its first commit (spec backend) is already in the base. The older adapter-plane, adapter-plane-46, adapter-plane-pr, adapter-hooks, conformance-on-3906 are superseded by it |
| test-adapter-on-upstream | cherry-picked 2 (conformance user.-prefix fix and test) |
| cesarops/fr-model-api, fr-llamacpp-options, fr-downloads-lifecycle | already in (rebased copies: cb6a1a1c4, de7532621, 31eff8fde, 3dd236c93, c031bbcfe, 993d8f8d5, 696dbfacb) |
| cesarops/fleet-2026-11-10 | superseded by fleet-all (older fleet) |
| iced-lemcake/nexus-tier3-2026-10-30 | Tier 3 membership superseded by the base's NexusManager (genesis pinning present); Cake/FreeToken/Movidius/REA parts NOT MERGED (see below) |
| iced-lemcake/movidius-rea-2026-10-29 | NOT MERGED: movidius/rea backends and Myriad NPU detection are written against the v2026.43 backend API; cherry-pick conflicts in CMakeLists.txt and the base uses generated descriptors. Needs regeneration with make-adapter, not a merge |
| iced-lemcake/freetoken-2026-10-28 | NOT MERGED: same reason (Cake and FreeToken backends of the 2026.43 API) |

## Conflicts and decisions to double-check

1. nexus relay upload (25a073edc): the base rewrote relay_http (node id, retry, reopen, probe). I kept the base's code and
   re-added `relay_http_upload` on top of it, with node id and `reopen`. A held small body keeps the base's retry; a body
   streamed while it arrives is consumed, so it is NOT retried. `HttpClient::post_stream` (body source) also takes the base's
   `StreamRequestOptions`. Tests from the branch kept (large, unsized, form, refused, unreachable upload); NexusManagerTest passes.
2. LAN list i18n.tsx: both sides kept (ZH_CN additions); duplicate "Forget this network" keys dropped (base already had them).
3. GPU picks: base's ModelDetailPanel kept (it already has `matchingDeviceOption(.., info)` and `serverUrl`); the picked notice uses `serverUrl`
   instead of the skipped commit's `serverId`. device-selection.runtime.cjs taken from the branch.
4. engine-plugins picks broke FacadeShapeTest and RegistryFactsTest. Tests unchanged. Fix: both ops uses go through one `ops_of` seam in
   model_manager.cpp, and the declared-models catalog is named `discovered:declared` (host-specific catalogs use that prefix). Reviewer: confirm
   the `ops_of` seam matches the intent of the "ops_for( ceiling 1" rule. Three adapter hook fingerprints refreshed with `tools/adapter_hook_map.py --update`
   (process_manager run_process_with_output signature, etc.); the build compiles against them.

## Build and test

Build: `cmake -S . -B /data/builds/lemonade-consolidate/build -G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON -DBUILD_WEB_APP=OFF
-DBUILD_TAURI_APP=OFF -DREQUIRE_LINUX_TRAY=OFF` (+ FETCHCONTENT_SOURCE_DIR_* pointing at /data/builds/lemonade-launch-build/_deps/*-src, offline), then
`cmake --build . --target lemond lemonade cpp-ci-tests`, `ctest -L cpp-ci`.

| Check | Baseline (base) | Final |
|---|---|---|
| lemond + lemonade + cpp-ci-tests build | ok | ok |
| ctest -L cpp-ci | 161/161 | 161/161 |
| python unit (schema_lock, comment_slop, version, strata_models, routing_fixtures, adapter_conformance_reference, modelscope_mirror) | all OK | all OK |
| test_api_contract.py, test_model_name_normalization.py | need a live server / openai module: not run as unit tests | same |
| adapter_spec ap2..ap16 (run.sh) | not run | all pass |
| adapter_hook_map --check | n/a | 48 hooks match after update |
| app tsc --noEmit, node runtime tests | not run | tsc clean; 66/66 pass (tauri-release-version run in the real tree) |
| cargo test --lib lan_servers (src-tauri) | not run | 11 passed |
