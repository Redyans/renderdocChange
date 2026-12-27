#pragma once

#include "data_types.h"

namespace BreadDraw
{
// Submitted vertices (index references for indexed draws), not VS invocations.
// Triangles describe the input topology before clipping or tessellation. Primitive
// restart and degenerate indices cannot be resolved without reading index data.
struct Stats
{
  uint64_t vertices = 0, triangles = 0, draws = 0;
  bool verticesKnown = true, trianglesKnown = true;

  void Add(const Stats &other)
  {
    // At most one draw per 32-bit event ID. Instance-expanded counts can overflow.
    draws += other.draws;
    verticesKnown = verticesKnown && other.verticesKnown && other.vertices <= UINT64_MAX - vertices;
    trianglesKnown =
        trianglesKnown && other.trianglesKnown && other.triangles <= UINT64_MAX - triangles;
    if(verticesKnown)
      vertices += other.vertices;
    if(trianglesKnown)
      triangles += other.triangles;
  }
};

inline const SDChunk *DrawChunk(const ActionDescription &action, const SDFile &file)
{
  if(action.events.empty())
    return NULL;
  const uint32_t index = action.events.back().chunkIndex;
  return index < file.chunks.size() ? file.chunks[index] : NULL;
}

inline Topology GLTopology(const SDChunk *chunk)
{
  const SDObject *mode = chunk ? chunk->FindChild("mode"_lit) : NULL;
  if(!mode || (!mode->IsEnum() && !mode->IsUInt()))
    return Topology::Unknown;

  // GLdrawmode is serialised with the OpenGL enum values.
  switch(mode->AsUInt64())
  {
    case 0: return Topology::PointList;
    case 1: return Topology::LineList;
    case 2: return Topology::LineLoop;
    case 3: return Topology::LineStrip;
    case 4: return Topology::TriangleList;
    case 5: return Topology::TriangleStrip;
    case 6: return Topology::TriangleFan;
    case 10: return Topology::LineList_Adj;
    case 11: return Topology::LineStrip_Adj;
    case 12: return Topology::TriangleList_Adj;
    case 13: return Topology::TriangleStrip_Adj;
    default: return Topology::Unknown;
  }
}

inline Stats Calculate(const ActionDescription &action, const SDFile &file, GraphicsAPI api,
                       Topology topology = Topology::Unknown)
{
  Stats ret;
  if(!action.children.empty() || (action.flags & ActionFlags::MultiAction) ||
     !(action.flags & (ActionFlags::Drawcall | ActionFlags::MeshDispatch)))
    return ret;

  ret.draws = 1;
  if(action.flags & ActionFlags::MeshDispatch)
  {
    ret.verticesKnown = ret.trianglesKnown = false;
    return ret;
  }

  if(api == GraphicsAPI::OpenGL)
  {
    const SDChunk *chunk = DrawChunk(action, file);
    if(chunk && chunk->name.beginsWith("glDrawTransformFeedback"))
    {
      // The GL replay backend records a placeholder count for these draws.
      ret.verticesKnown = ret.trianglesKnown = false;
      return ret;
    }
    if(topology == Topology::Unknown)
      topology = GLTopology(chunk);
    // Indirect subcommands may only carry the arguments. Mode is on the parent.
    if(topology == Topology::Unknown && action.parent &&
       (action.parent->flags & ActionFlags::MultiAction))
      topology = GLTopology(DrawChunk(*action.parent, file));
  }

  const uint64_t n = action.numIndices;
  // Non-instanced GL multi-draw children can leave numInstances at its default.
  const uint64_t instances =
      !action.numInstances && !(action.flags & ActionFlags::Instanced) ? 1 : action.numInstances;
  ret.vertices = n * instances;
  if(!ret.vertices)
    return ret;

  // Start a new primitive sequence per instance.
  switch(topology)
  {
    case Topology::TriangleList: ret.triangles = n / 3; break;
    case Topology::TriangleStrip:
    case Topology::TriangleFan: ret.triangles = n >= 3 ? n - 2 : 0; break;
    case Topology::TriangleList_Adj: ret.triangles = n / 6; break;
    case Topology::TriangleStrip_Adj: ret.triangles = n >= 6 ? n / 2 - 2 : 0; break;
    case Topology::PointList:
    case Topology::LineList:
    case Topology::LineStrip:
    case Topology::LineLoop:
    case Topology::LineList_Adj:
    case Topology::LineStrip_Adj: break;
    default: ret.trianglesKnown = false; break;
  }
  ret.triangles *= instances;
  return ret;
}
}

#if ENABLE_UNIT_TESTS && defined(BREAD_DRAW_TESTS)
#include "3rdparty/catch/catch.hpp"

TEST_CASE("Submitted geometry and draw totals", "[eventbrowser][filter][drawstats]")
{
  using namespace BreadDraw;
  SDFile file;
  ActionDescription a;
  a.flags = ActionFlags::Drawcall | ActionFlags::Indexed | ActionFlags::Instanced;
  a.numIndices = 8;
  a.numInstances = 3;
  auto count = [&](Topology t) { return Calculate(a, file, GraphicsAPI::Vulkan, t); };
  Stats total = count(Topology::TriangleList);
  CHECK(total.vertices == 24);
  CHECK(total.triangles == 6);
  CHECK(total.draws == 1);
  CHECK(count(Topology::TriangleStrip).triangles == 18);
  CHECK(count(Topology::TriangleFan).triangles == 18);
  CHECK(count(Topology::TriangleList_Adj).triangles == 3);
  CHECK(count(Topology::TriangleStrip_Adj).triangles == 6);
  CHECK(count(Topology::LineList).triangles == 0);
  CHECK_FALSE(count(Topology::PatchList).trianglesKnown);
  total.Add(count(Topology::Unknown));
  CHECK(total.draws == 2);
  CHECK(total.vertices == 48);
  CHECK_FALSE(total.trianglesKnown);
  a.numInstances = 0;
  CHECK(count(Topology::Unknown).trianglesKnown);
  CHECK(count(Topology::TriangleList).vertices == 0);
  CHECK(count(Topology::TriangleList).draws == 1);
  a.numInstances = a.numIndices = UINT32_MAX;
  total = count(Topology::TriangleList);
  CHECK(total.vertices == uint64_t(UINT32_MAX) * UINT32_MAX);
  total.Add(count(Topology::TriangleList));
  CHECK_FALSE(total.verticesKnown);
  CHECK(total.trianglesKnown);
  a.flags = ActionFlags::Dispatch;
  CHECK(count(Topology::Unknown).draws == 0);
  a.flags = ActionFlags::MeshDispatch;
  CHECK(count(Topology::Unknown).draws == 1);
  CHECK_FALSE(count(Topology::Unknown).verticesKnown);
  a.children.push_back(ActionDescription());
  CHECK(count(Topology::Unknown).draws == 0);
}

TEST_CASE("GL draw mode and synthetic subcommands", "[eventbrowser][filter][drawstats]")
{
  using namespace BreadDraw;
  SDFile file;
  SDChunk *draw = new SDChunk("glMultiDrawElements"_lit);
  draw->AddAndOwnChild(makeSDUInt32("mode"_lit, 4));
  file.chunks.push_back(draw);
  ActionDescription parent, a;
  parent.flags = ActionFlags::MultiAction;
  parent.events.push_back(APIEvent());
  a.flags = ActionFlags::Drawcall;
  a.numIndices = 9;
  a.parent = &parent;
  CHECK(Calculate(a, file, GraphicsAPI::OpenGL).triangles == 3);
  a.parent = NULL;
  CHECK_FALSE(Calculate(a, file, GraphicsAPI::OpenGL).trianglesKnown);
  a.events.push_back(APIEvent());
  CHECK(Calculate(a, file, GraphicsAPI::OpenGL).triangles == 3);
  file.chunks.push_back(new SDChunk("glDrawTransformFeedback"_lit));
  a.events.back().chunkIndex = 1;
  CHECK_FALSE(Calculate(a, file, GraphicsAPI::OpenGL).verticesKnown);
}
#endif
