#pragma once

#include <QDateTime>
#include <QMap>
#include <QVector>
#include <algorithm>
#include <cmath>
#include "AndroidMetrics.h"

namespace MonitorData
{
enum Metric
{
  Frame,
  FPS,
  CPU,
  GPU,
  UID,
  Memory,
  Temperature,
  Frequency,
  Count
};

struct Row
{
  qint64 ms = 0;
  AndroidReading sample;
  int marker = 0;
  double value(int metric) const
  {
    switch(metric)
    {
      case Frame: return sample.frameMs;
      case FPS: return sample.fps;
      case CPU: return sample.cpu;
      case GPU: return sample.gpu;
      case UID: return sample.uidGpu;
      case Memory: return sample.memoryMB;
      case Temperature: return sample.temp;
      case Frequency: return sample.gpuMHz;
      default: return -1;
    }
  }
};

struct Rule
{
  int metric = Frame;
  bool low = false;
  double limit = 33.3;
  int consecutive = 1;
  int streak = 0;
  bool test(double v)
  {
    if(!qIsFinite(v) || v < 0 || (low ? v > limit : v < limit))
      streak = 0;
    else if(streak < consecutive)
      ++streak;
    return streak >= consecutive;
  }
  bool match(const Row &r)
  {
    // Cached sensor readings are for the display, not additional observations.
    if((metric == UID || metric == Temperature) && !r.sample.slowFresh)
      return false;
    // A low peak means the entire sample is below the limit.
    if(metric != Frame || low || r.sample.frames.isEmpty())
      return test(r.value(metric));
    bool hit = false;
    for(double dt : r.sample.frames)
      hit |= test(dt);
    return hit;
  }
};

struct Rules
{
  int cooldown = 30, maximum = 10, frames = 1, interval = 500;
  QVector<Rule> thresholds = {{Frame, false, 33.3, 1}};
  int count = 0;
  qint64 next = 0;
  void reset()
  {
    next = count = 0;
    for(auto &rule : thresholds)
      rule.streak = 0;
  }
  int check(const Row &r)
  {
    if(!r.sample.pid)
    {
      for(auto &rule : thresholds)
        rule.streak = 0;
      return -1;
    }
    if(count >= maximum || r.ms < next)
      return -1;
    int found = -1;
    for(int i = 0; i < thresholds.size(); ++i)
      if(thresholds[i].match(r) && found < 0)
        found = i;
    if(found >= 0)
    {
      ++count;
      next = r.ms + 1000LL * cooldown;
      for(auto &rule : thresholds)
        rule.streak = 0;
    }
    return found;
  }
};

struct Summary
{
  double low = -1, high = -1, average = -1, p95 = -1, p99 = -1, fps = -1, slowFPS = -1;
  qint64 lowTime = -1, highTime = -1;
  int samples = 0, frames = 0;
};

inline Summary summarize(const QVector<Row> &rows, int metric, qint64 start, qint64 end)
{
  Summary s;
  double sum = 0, elapsed = 0;
  QVector<double> dts;
  for(const Row &r : rows)
  {
    if(r.ms < start || r.ms > end)
      continue;
    const double v = r.value(metric);
    if(v >= 0 && qIsFinite(v))
    {
      if(s.low < 0 || v < s.low)
        s.low = v, s.lowTime = r.ms;
      if(s.high < 0 || v > s.high)
        s.high = v, s.highTime = r.ms;
      sum += v;
      ++s.samples;
    }
    for(double dt : r.sample.frames)
      if(dt > 0 && qIsFinite(dt))
      {
        elapsed += dt;
        dts.push_back(dt);
      }
  }
  if(s.samples)
    s.average = sum / s.samples;
  if(!dts.empty())
  {
    s.frames = dts.size();
    s.fps = 1000.0 * s.frames / elapsed;
    auto percentile = [&](int p) {
      auto nth = dts.begin() + (s.frames * p - 1) / 100;
      std::nth_element(dts.begin(), nth, dts.end());
      return *nth;
    };
    s.p95 = percentile(95);
    s.p99 = percentile(99);
    if(s.frames >= 100)
    {
      const int n = (s.frames + 99) / 100;
      std::nth_element(dts.begin(), dts.end() - n, dts.end());
      double slow = 0;
      for(int i = s.frames - n; i < s.frames; i++)
        slow += dts[i];
      s.slowFPS = n * 1000.0 / slow;
    }
  }
  return s;
}

inline bool sameTarget(const QString &host, const QString &name, quint32 targetPID,
                       const QString &serial, const QString &packageName, quint32 pid)
{
  return !serial.isEmpty() && !packageName.isEmpty() && host == QStringLiteral("adb://") + serial &&
         pid != 0 && pid == targetPID && name == packageName;
}
}
