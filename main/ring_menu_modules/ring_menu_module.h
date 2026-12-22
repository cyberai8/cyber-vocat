#pragma once

class Application;
class Board;

namespace vocat {
class VocatUiDisplay;
}

struct RingMenuActionContext {
    Application& app;
    Board& board;
    vocat::VocatUiDisplay* emote_display;
    int touch_x;
    int touch_y;
    int segment;
};
