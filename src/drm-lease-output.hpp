#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

struct DisplayConnector {
    std::string id;
    std::string name;
};

class DrmLeaseOutput {
public:
    DrmLeaseOutput();
    ~DrmLeaseOutput();
    DrmLeaseOutput(const DrmLeaseOutput &) = delete;
    DrmLeaseOutput &operator=(const DrmLeaseOutput &) = delete;

    bool Enumerate(std::vector<DisplayConnector> &connectors, std::string &error);
    bool Open(const std::string &connector, uint32_t width, uint32_t height,
              uint32_t refresh_hz, std::string &error);
    bool Present(const std::vector<uint8_t> &bgra, bool vsync, std::string &error);
    void Close();

    uint32_t Width() const;
    uint32_t Height() const;
    uint32_t RefreshHz() const;
    std::string Name() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
