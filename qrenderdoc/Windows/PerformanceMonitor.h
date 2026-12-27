#pragma once

class QWidget;
class MainWindow;
struct ICaptureContext;

QWidget *CreatePerformanceMonitor(ICaptureContext &ctx, MainWindow *main);
