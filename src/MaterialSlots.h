#pragma once

#include "Common.h"
#include "Rendering.h"
#include "SceneObject.h"

#include <string>

// Material slots of a model renderer: which part of the mesh each one covers, and what surface
// it is. Slot 0 is the object's own material, slot k is additionalMaterialPaths[k - 1].

// The mesh a Mesh / ConvexMesh collider is built from: the renderer's mesh, or the one part
// collider.materialSlot picks. Null when the object draws no imported mesh.
const OBJLoader::LoadedMesh* ColliderMeshInfo(const SceneObject& obj);

// The material slot of the surface nearest to a world-space point (a contact or ray hit).
// 0 for an object with one material.
int MaterialSlotAtPoint(const SceneObject& obj, const glm::vec3& worldPoint);

// What a hit at `worldPoint` touched: the tag of the material there, or the object's own tag
// when that material has none. A null point gives the object's tag.
const std::string& SurfaceTagAtPoint(const SceneObject& obj, const glm::vec3* worldPoint);
