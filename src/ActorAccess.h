// SPDX-License-Identifier: GPL-3.0-or-later WITH LicenseRef-Modding-Exception
#pragma once

namespace party {
enum class SceneState { unavailable, noCell, detached, noModel, changed, ready };

// Only for game-thread inspection, never an authorization to cache scene pointers.
// A model can still exist while its cell is detaching. Recheck after the virtual
// 3D query; a new cell must pass its own checks on a later visit.
template <class Actor>
SceneState InspectScene(const Actor* actor)
{
    if (!actor || actor->IsDeleted() || actor->IsDisabled()) return SceneState::unavailable;
    const auto* cell = actor->GetParentCell();
    if (!cell) return SceneState::noCell;
    const auto attached = [&] { return cell->IsAttached() && cell->GetRuntimeData().loadedData; };
    if (!attached()) return SceneState::detached;
    if (!actor->Is3DLoaded()) return SceneState::noModel;
    if (actor->GetParentCell() != cell || !attached()) return SceneState::changed;
    return SceneState::ready;
}
}
