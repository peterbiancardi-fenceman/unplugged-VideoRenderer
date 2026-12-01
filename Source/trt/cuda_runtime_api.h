// ClipGuard 2.141.0: a stand-in for the CUDA SDK header, with only the types the TensorRT
// headers name. The CUDA runtime itself is loaded at run time (RifeTrt.h).
#pragma once
typedef struct CUstream_st* cudaStream_t;
typedef struct CUevent_st* cudaEvent_t;
typedef int cudaError_t;
