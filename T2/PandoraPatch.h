#pragma once

#include <iosfwd>
#include <string>
#include <vector>

void WritePandoraPatch(std::ostream& output, const std::string& modCode,
    const std::vector<std::vector<std::string>>& nodes,
    const std::vector<std::string>& priorityNodes = {});
