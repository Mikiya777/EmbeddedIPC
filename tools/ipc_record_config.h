#ifndef EMBEDDEDIPC_TOOLS_IPC_RECORD_CONFIG_H_
#define EMBEDDEDIPC_TOOLS_IPC_RECORD_CONFIG_H_

#include "embeddedipc/pipeline/recording_pipeline.h"

namespace EMBEDDEDIPC::TOOLS {
PIPELINE::RecordingConfig ParseRecordingConfig(int argc, char* argv[],
                                               bool network_enabled);
}
#endif
