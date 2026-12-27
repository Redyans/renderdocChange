#pragma once

#include <QList>
#include <QMap>
#include <QObject>
#include "DrawStatistics.h"

class CaptureContext;
struct ICaptureContext;

// One instance per open capture. All access to the cache is on the GUI thread.
// Replay work only sees a copy of the requested IDs and returns owned values.
class FrameMetrics : public QObject
{
public:
  static FrameMetrics &Get(ICaptureContext &ctx);
  static QString Milliseconds(double seconds);
  void Request(const QList<GPUCounter> &counters, bool force = false);
  void Invalidate();
  void RetainSelection(const QList<GPUCounter> &counters);
  void SetTopologies(const QMap<uint32_t, Topology> &topologies);
  bool Pending() const { return !m_InFlight.isEmpty(); }
  bool TimingPending() const { return m_InFlight.contains(GPUCounter::EventGPUDuration); }
  bool HasTiming() const { return m_Values.contains(GPUCounter::EventGPUDuration); }
  uint64_t TimingRevision() const { return m_Revision; }
  const rdcarray<CounterResult> &Timings() const;
  void Results(const QList<GPUCounter> &counters, rdcarray<CounterDescription> &descriptions,
               rdcarray<CounterResult> &results) const;
  const QMap<uint32_t, BreadDraw::Stats> &Draws();
  BreadDraw::Stats StatsForEID(uint32_t eid);
  void EventFilterChanged();

private:
  explicit FrameMetrics(CaptureContext &ctx) : m_Ctx(ctx) {}
  BreadDraw::Stats Collect(const rdcarray<ActionDescription> &actions);
  void Notify();
  CaptureContext &m_Ctx;
  QMap<uint32_t, BreadDraw::Stats> m_Draws, m_Groups;
  QMap<uint32_t, Topology> m_Topologies;
  QList<GPUCounter> m_InFlight;
  QMap<GPUCounter, CounterDescription> m_Descriptions;
  QMap<GPUCounter, rdcarray<CounterResult>> m_Values;
  uint64_t m_Generation = 0, m_Revision = 0;
};
