#include "PULSEFILTER.h"

// Handlers dispatched from one GPIO interrupt land microseconds apart. 2ms leaves room
// for the two lines to break at slightly different instants, while staying far too tight
// for an already-dwelling reed contact to be mistaken for a coincidence — the comparison
// is between edge times, not pin levels, so a switch that closed 50ms ago is invisible.
static const uint64_t COINCIDENCE_US = 2000;

static volatile uint64_t s_lastEdgeUs[PulseFilter::CHANNEL_COUNT] = {0, 0};
static PulseFilter::UndoFn s_undo[PulseFilter::CHANNEL_COUNT] = {nullptr, nullptr};
static volatile uint32_t s_rejects = 0;

void PulseFilter::setUndoHandler(Channel ch, UndoFn fn) { s_undo[ch] = fn; }

uint32_t PulseFilter::rejects() { return s_rejects; }

void PulseFilter::resetRejects() { s_rejects = 0; }

bool IRAM_ATTR PulseFilter::accept(Channel ch, uint64_t nowUs) {
    uint8_t other = (ch == WIND) ? RAIN : WIND;
    uint64_t otherEdgeUs = s_lastEdgeUs[other];

    if (otherEdgeUs != 0 && (nowUs - otherEdgeUs) < COINCIDENCE_US) {
        s_rejects++;
        if (s_undo[other]) s_undo[other]();

        // Both edges are being rolled back, so neither may be undone a second time by a
        // third edge arriving inside the same window.
        s_lastEdgeUs[other] = 0;
        s_lastEdgeUs[ch] = 0;
        return false;
    }

    s_lastEdgeUs[ch] = nowUs;
    return true;
}
