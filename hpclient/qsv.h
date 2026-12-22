#pragma once
#include <cstdint>
#include <memory>

struct AVFrame;
struct ID3D11Device;
struct QsvDecoder;

// One complete Annex-B access unit. A successful call can buffer the frame.
bool decode_qsv(std::shared_ptr<QsvDecoder>& decoder, ID3D11Device* device, uint8_t* data, uint32_t size,
                std::shared_ptr<AVFrame>& output);
