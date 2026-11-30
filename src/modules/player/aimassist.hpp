#pragma once

#include "../Module.hpp"

class AimAssistModule : public Module {
public:
    AimAssistModule();
    void onInit() override;
    void onMenuRegistered() override;
    void loadConfig(const nlohmann::json& j) override;
    void saveConfig(nlohmann::json& j) override;

private:
    float m_range = 4.5f;
    float m_strength = 0.4f;
};
