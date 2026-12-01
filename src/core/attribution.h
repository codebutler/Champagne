#pragma once
namespace champagne::attribution {
bool enabled();
void mark(const char* label);
class IdleSample {
    double cpu_ = 0, wall_ = 0;

  public:
    IdleSample();
    ~IdleSample();
};
} // namespace champagne::attribution
