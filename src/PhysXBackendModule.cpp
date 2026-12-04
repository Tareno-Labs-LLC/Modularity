// Entry point that turns the PhysX backend into a loadable physics module
// (libmodularity_physics_physx). Built only when MODULARITY_PHYSX_AS_MODULE=ON.
#include "PhysicsBackendFactory.h"
#include "PhysicsSystem.h"

MODU_DEFINE_PHYSICS_MODULE("PhysX", "PhysX", PhysicsSystem)
