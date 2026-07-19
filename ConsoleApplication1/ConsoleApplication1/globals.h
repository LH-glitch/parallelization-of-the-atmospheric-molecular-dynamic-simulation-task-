#pragma once
// Global flag set at Simulation construction time; all downstream
// constructors (Grid, Forces, AtmosphereAnalyzer, FlowTracker) can read it.
extern bool g_summary_only;
