#ifndef CROSSDESK_GUI_ISOLATED_FIR_TRACE_H_
#define CROSSDESK_GUI_ISOLATED_FIR_TRACE_H_

#include <filesystem>

namespace crossdesk::isolated_fir_trace {

// Process-local, read-only RTCP FIR tracing for an armed isolated test.
bool Install(const std::filesystem::path& out_dir);
void Shutdown();

}  // namespace crossdesk::isolated_fir_trace

#endif
