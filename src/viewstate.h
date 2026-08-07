#pragma once

#include <cstdint>

// First real building block of the DLSS-G runtime port (docs/windgk_dlssg_investigation.md,
// Addendum 2 "Ablage" and Addendum 4). It is the direct counterpart of the snapshot store
// the NativeDLSSG proxy keeps in its .data segment: a camera hook publishes the view data
// of every view it sees, the largest view of a frame wins, and the previous frame is kept
// so a clipToPrevClip can be built later.
//
// Deliberately dependency free: no Streamline, no DX12, no logging, no allocation. It only
// collects data. Whoever consumes it (the NGX hook, later) is not this module's business.
namespace ViewState
{
    struct Snapshot
    {
        uint64_t frameIndex = 0;        // frame this snapshot belongs to
        uint64_t pixelCount = 0;        // (right-left) * (bottom-top), the "which view is the main view" key
        int32_t  rect[4]{};             // FIntRect left, top, right, bottom (+0x25D0)
        double   projectionNoJitter[16]{}; // substructure +0x080, the projection WITHOUT the TAA jitter
        double   viewMatrix[16]{};      // substructure +0x180, world -> view, orthonormal 3x3
        double   cameraPos[3]{};        // +0xB08, camera world position
        double   fovY = 0.0;            // degrees, 2*atan(1/P[1][1])
        double   aspect = 0.0;          // P[1][1] / P[0][0]
        double   nearPlane = 0.0;       // |P[3][2]| (reversed Z)
        bool     valid = false;
    };

    // Called from the camera mid-hook on the render thread, potentially several times per
    // frame (one call per view). Reads the object, validates it and stores it only if every
    // check passes. Never allocates, never logs, never writes to the object.
    void Publish(const void* viewObject);

    // Preferred frame boundary: called once per presented frame (the Present hook will do
    // that once it exists). Rotates current -> previous and starts a new frame.
    void BeginFrame();

    bool GetCurrent(Snapshot& out);
    bool GetPrevious(Snapshot& out);
    uint64_t FrameIndex();

    // Liveness counters for the reporter. Without them a stalled snapshot is ambiguous:
    // it can mean the hook stopped firing, or that the hook still fires and the frame
    // selection below throws every candidate away - two very different bugs that look
    // identical in the log. Publish() only bumps two atomics; the reader takes the values
    // and resets them to zero, so every reported number covers exactly one report interval.
    struct PublishCounters
    {
        uint64_t calls = 0;   // Publish() entered with a non-null pointer
        uint64_t stored = 0;  // candidate passed validation and became the frame's snapshot
    };

    PublishCounters TakePublishCounters();
}
