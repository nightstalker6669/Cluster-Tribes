#pragma once
#include <string>
#include <utility>
#include "json.hpp"

std::pair<int, nlohmann::json> Call(unsigned short port, const std::string& map, const std::string& token, const std::string& action, const nlohmann::json& body);
