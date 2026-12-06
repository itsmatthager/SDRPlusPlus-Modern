#pragma once
#include <string>

namespace sourcemenu {
    void init();
    void draw(void* ctx);
    void selectSource(std::string name);
    std::string getSelectedSource();
    void setSimpleMode(bool simple);
}