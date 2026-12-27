#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include "Code/QRDUtils.h"
#include "EventBrowser.h"
#include "FrameMetrics.h"

// Copy only the selected work item and the already published counters. No replay calls.
inline QJsonObject ShaderDrawReport(ICaptureContext &ctx, uint32_t eid)
{
  if(!eid || !ctx.IsCaptureLoaded())
    return {};
  const ActionDescription *a = ctx.GetAction(eid);
  if(!a || a->eventId != eid || !a->children.empty() ||
     !(a->flags & (ActionFlags::Drawcall | ActionFlags::MeshDispatch | ActionFlags::Dispatch |
                   ActionFlags::DispatchRay)))
    return {};

  const auto &file = ctx.GetStructuredFile();
  const auto api = ctx.APIProps().pipelineType;
  QJsonObject draw;
  draw[QStringLiteral("eid")] = int(eid);
  draw[QStringLiteral("frameNumber")] = double(ctx.FrameInfo().frameNumber);
  draw[QStringLiteral("name")] = QString(a->GetName(file));
  draw[QStringLiteral("api")] = ToQStr(api);
  draw[QStringLiteral("replayTarget")] = ctx.Replay().CurrentRemote().IsConnected()
                                           ? QStringLiteral("remote")
                                           : QStringLiteral("local");
  QJsonArray path;
  for(auto p = a->parent; p; p = p->parent)
    path.prepend(QString(p->GetName(file)));
  draw[QStringLiteral("markers")] = path;

  if(ctx.HasEventBrowser())
  {
    auto browser = static_cast<EventBrowser *>(ctx.GetEventBrowser());
    const double ms = browser->EventMilliseconds(eid);
    const double percent = browser->EventPercent(eid);
    const double total = browser->EventMilliseconds(0);
    if(ms > 0.0)
      draw[QStringLiteral("gpuMs")] = ms;
    if(percent >= 0.0)
      draw[QStringLiteral("gpuPercent")] = percent;
    if(total > 0.0)
      draw[QStringLiteral("frameGpuMs")] = total;
  }

  if(a->flags & (ActionFlags::Drawcall | ActionFlags::MeshDispatch))
  {
    // Never use the current topology for a different event in a pinned window.
    Topology topology = Topology::Unknown;
    if(ctx.CurEvent() == eid)
      topology = ctx.CurPipelineState().GetPrimitiveTopology();
    else if(api == GraphicsAPI::OpenGL)
      topology = BreadDraw::GLTopology(BreadDraw::DrawChunk(*a, file));
    const auto stats = topology == Topology::Unknown ? FrameMetrics::Get(ctx).StatsForEID(eid)
                                                     : BreadDraw::Calculate(*a, file, api, topology);
    if(topology != Topology::Unknown)
      draw[QStringLiteral("topology")] = ToQStr(topology);
    if(stats.draws)
    {
      draw[QStringLiteral("drawCalls")] = double(stats.draws);
      if(stats.verticesKnown)
      {
        const bool indexed = bool(a->flags & ActionFlags::Indexed);
        draw[QStringLiteral("indexed")] = indexed;
        if(indexed)
          draw[QStringLiteral("indexCount")] = double(a->numIndices);
        draw[QStringLiteral("instanceCount")] =
            double(!a->numInstances && !(a->flags & ActionFlags::Instanced) ? 1 : a->numInstances);
        draw[QStringLiteral("vertexCount")] = double(stats.vertices);
      }
      if(stats.trianglesKnown)
        draw[QStringLiteral("triangleCount")] = double(stats.triangles);
    }
  }
  return draw;
}
