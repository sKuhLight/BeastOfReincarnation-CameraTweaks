#include "stdafx.h"
#include "viewstate.h"

#include <cmath>

// Layout source: docs/windgk_dlssg_investigation.md, Addendum 4 (verified in the running
// game, not derived from the Steam build). Every offset below was read back from a live
// view object and cross-checked against the numbers the engine produced.
//
//   +0x1AF9  uint8      flag; != 0 selects substructure +0xBC90, == 0 selects +0x370
//   +0x25D0  FIntRect   left, top, right, bottom (render resolution)
//   +0xB08   3x double  camera world position
//   substructure (FViewMatrices, four FMatrix44d of 128 bytes each):
//     +0x000 projection WITH TAA jitter
//     +0x080 projection WITHOUT jitter   <- what Streamline wants as cameraViewToClip
//     +0x100 inverse projection
//     +0x180 view matrix (world -> view, orthonormal 3x3)
namespace ViewState
{
    namespace
    {
        constexpr uintptr_t OffGateFlag = 0x1AF9;
        constexpr uintptr_t OffViewRect = 0x25D0;
        constexpr uintptr_t OffPosition = 0xB08;
        constexpr uintptr_t OffSubA     = 0x370;   // flag == 0
        constexpr uintptr_t OffSubB     = 0xBC90;  // flag != 0

        constexpr uintptr_t SubOffProjectionNoJitter = 0x080;
        constexpr uintptr_t SubOffViewMatrix         = 0x180;

        // Highest byte the reads below touch: 0xBC90 + 0x180 + 128.
        constexpr size_t ObjectSize = 0xBE90;

        constexpr double Pi = 3.14159265358979323846;

        // Validation window. Everything outside means "this is not the object we think it
        // is", and then nothing is published - the collector is fail-closed by design.
        constexpr double MinFovY   = 10.0;
        constexpr double MaxFovY   = 170.0;
        constexpr double MinAspect = 0.2;
        constexpr double MaxAspect = 5.0;
        constexpr double OrthoTolerance = 0.01;
        constexpr int32_t MinExtent = 1;
        constexpr int32_t MaxExtent = 0x4000;

        // Plain old data: the SEH copy must live in a function without C++ unwinding, so
        // nothing with a destructor may appear in it.
        struct RawView
        {
            uint8_t gateFlag;
            int32_t rect[4];
            double  projection[16];
            double  view[16];
            double  position[3];
        };

        SRWLOCK   stateLock = SRWLOCK_INIT;
        Snapshot  current{};
        Snapshot  previous{};
        bool      havePrevious = false;
        bool      publishedThisFrame = false;
        uint64_t  frameIndex = 0;
        bool      beginFrameSeen = false;

        // One-entry memo for the readability probe. VirtualQuery is a kernel transition and
        // Publish() runs several times per frame on the render thread; the same view object
        // is usually hit more than once, so this removes most of those calls. Staleness is
        // harmless: the SEH copy below catches a page that went away in the meantime.
        std::atomic<const void*> lastProbedBase{ nullptr };

        std::atomic<uint64_t> publishCalls{ 0 };
        std::atomic<uint64_t> publishStored{ 0 };

        // Tolerance for "has this view changed". Mixed absolute/relative so the same
        // constant works for matrix elements around 1.0 and for UE world coordinates in
        // the hundreds of thousands.
        constexpr double ChangeEpsilon = 1e-9;

        bool Differs(const double* a, const double* b, size_t count)
        {
            for (size_t i = 0; i < count; ++i) {
                const double scale = std::max({ 1.0, std::abs(a[i]), std::abs(b[i]) });
                if (std::abs(a[i] - b[i]) > ChangeEpsilon * scale) return true;
            }
            return false;
        }

        // Same guard the NativeDLSSG proxy uses: every region covering the object has to be
        // committed and readable.
        bool RangeIsReadable(const uint8_t* base, size_t size)
        {
            if (!base) return false;

            const auto start = reinterpret_cast<uintptr_t>(base);
            if (start < 0x10000 || start > UINTPTR_MAX - size) return false;

            const uint8_t* const end = base + size;
            for (const uint8_t* cursor = base; cursor < end;) {
                MEMORY_BASIC_INFORMATION mbi{};
                if (VirtualQuery(cursor, &mbi, sizeof(mbi)) != sizeof(mbi)) return false;
                if (mbi.State != MEM_COMMIT) return false;
                if (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) return false;

                const auto* next = static_cast<const uint8_t*>(mbi.BaseAddress) + mbi.RegionSize;
                if (next <= cursor) return false;
                cursor = next;
            }
            return true;
        }

        // VirtualQuery can go stale between the check and the read, so the copy is wrapped
        // in SEH as well. POD only, no C++ objects.
        bool CopyRawView(const uint8_t* base, RawView& out)
        {
            __try {
                out.gateFlag = *(base + OffGateFlag);
                memcpy(out.rect, base + OffViewRect, sizeof(out.rect));

                const uintptr_t sub = out.gateFlag != 0 ? OffSubB : OffSubA;
                memcpy(out.projection, base + sub + SubOffProjectionNoJitter, sizeof(out.projection));
                memcpy(out.view, base + sub + SubOffViewMatrix, sizeof(out.view));
                memcpy(out.position, base + OffPosition, sizeof(out.position));
                return true;
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        bool AllFinite(const double* values, size_t count)
        {
            for (size_t i = 0; i < count; ++i)
                if (!std::isfinite(values[i])) return false;
            return true;
        }

        // "Is the upper-left 3x3 a rotation" - the cheapest way to tell a real view matrix
        // from an arbitrary 128 byte block that happens to be finite.
        bool IsOrthonormal3x3(const double* m)
        {
            for (int col = 0; col < 3; ++col) {
                double sum = 0.0;
                for (int row = 0; row < 3; ++row) sum += m[row * 4 + col] * m[row * 4 + col];
                if (std::abs(std::sqrt(sum) - 1.0) > OrthoTolerance) return false;
            }

            static constexpr int pairs[3][2] = { {0, 1}, {0, 2}, {1, 2} };
            for (int p = 0; p < 3; ++p) {
                double sum = 0.0;
                for (int row = 0; row < 3; ++row) sum += m[row * 4 + pairs[p][0]] * m[row * 4 + pairs[p][1]];
                if (std::abs(sum) > OrthoTolerance) return false;
            }
            return true;
        }

        bool BuildSnapshot(const RawView& raw, Snapshot& out)
        {
            const int64_t width = static_cast<int64_t>(raw.rect[2]) - raw.rect[0];
            const int64_t height = static_cast<int64_t>(raw.rect[3]) - raw.rect[1];
            if (width < MinExtent || width > MaxExtent || height < MinExtent || height > MaxExtent)
                return false;

            if (!AllFinite(raw.projection, 16)) return false;
            if (!AllFinite(raw.view, 16)) return false;
            if (!AllFinite(raw.position, 3)) return false;
            if (!IsOrthonormal3x3(raw.view)) return false;

            const double m00 = raw.projection[0];
            const double m11 = raw.projection[5];
            if (!(m11 > 1e-9) || std::abs(m00) < 1e-12) return false;

            const double fovY = 2.0 * std::atan(1.0 / m11) * (180.0 / Pi);
            const double aspect = m11 / m00;
            if (fovY < MinFovY || fovY > MaxFovY) return false;
            if (aspect < MinAspect || aspect > MaxAspect) return false;

            out.pixelCount = static_cast<uint64_t>(width) * static_cast<uint64_t>(height);
            for (int i = 0; i < 4; ++i) out.rect[i] = raw.rect[i];
            memcpy(out.projectionNoJitter, raw.projection, sizeof(out.projectionNoJitter));
            memcpy(out.viewMatrix, raw.view, sizeof(out.viewMatrix));
            memcpy(out.cameraPos, raw.position, sizeof(out.cameraPos));
            out.fovY = fovY;
            out.aspect = aspect;
            out.nearPlane = std::abs(raw.projection[14]); // P[3][2], reversed Z
            out.valid = true;
            return true;
        }

        // Caller holds the lock exclusively.
        void RotateFrameLocked()
        {
            if (publishedThisFrame && current.valid) {
                previous = current;
                havePrevious = true;
            }
            ++frameIndex;
            publishedThisFrame = false;
        }
    }

    void BeginFrame()
    {
        AcquireSRWLockExclusive(&stateLock);
        beginFrameSeen = true;
        RotateFrameLocked();
        ReleaseSRWLockExclusive(&stateLock);
    }

    void Publish(const void* viewObject)
    {
        const auto* base = static_cast<const uint8_t*>(viewObject);
        if (!base) return;

        publishCalls.fetch_add(1, std::memory_order_relaxed);

        if (lastProbedBase.load(std::memory_order_relaxed) != viewObject) {
            if (!RangeIsReadable(base, ObjectSize)) return;
            lastProbedBase.store(viewObject, std::memory_order_relaxed);
        }

        RawView raw{};
        if (!CopyRawView(base, raw)) return;

        Snapshot candidate{};
        if (!BuildSnapshot(raw, candidate)) return;

        AcquireSRWLockExclusive(&stateLock);

        // Frame detection. BeginFrame() is the real answer and takes over permanently as
        // soon as it has been called once (the Present hook will do that). Until then the
        // fallback below applies - and it is an INTERIM HEURISTIC, not a frame boundary:
        // the view object carries no frame counter we could read.
        //
        //   A new frame is assumed when a view arrives whose pixel count is not larger than
        //   the best view of the current frame AND whose projection, view matrix or camera
        //   position differs from it (mixed absolute/relative epsilon, see Differs()).
        //
        // The first version of this compared the PROJECTION alone. That was wrong: moving
        // the camera changes only the VIEW matrix, so at a constant FOV no new frame was
        // ever detected. publishedThisFrame stayed true, and since every view of this build
        // reports the same pixel count, the strict ">" in the selection below then discarded
        // every later candidate. In the log the camera position sat frozen for half a minute
        // and only jumped when the FOV changed.
        //
        // Known and deliberately accepted cost: when one real frame contains several
        // DIFFERENT views of equal pixel count, each of them opens a "frame" here. So
        // frameIndex counts view groups rather than presented frames, and the stored
        // snapshot is the last view of such a group instead of the main view. That is
        // tolerable while the snapshot is only read for diagnostics; it must not stay once
        // Streamline constants are built from it, which is exactly what BeginFrame() fixes.
        if (!beginFrameSeen && publishedThisFrame) {
            const bool notLarger = candidate.pixelCount <= current.pixelCount;
            const bool viewMoved =
                Differs(candidate.projectionNoJitter, current.projectionNoJitter, 16) ||
                Differs(candidate.viewMatrix, current.viewMatrix, 16) ||
                Differs(candidate.cameraPos, current.cameraPos, 3);
            if (notLarger && viewMoved)
                RotateFrameLocked();
        }

        // Largest view of the frame wins, exactly like the proxy: that filters out shadow
        // and reflection views without needing to know anything about them.
        if (!publishedThisFrame || candidate.pixelCount > current.pixelCount) {
            candidate.frameIndex = frameIndex;
            current = candidate;
            publishedThisFrame = true;
            publishStored.fetch_add(1, std::memory_order_relaxed);
        }

        ReleaseSRWLockExclusive(&stateLock);
    }

    bool GetCurrent(Snapshot& out)
    {
        AcquireSRWLockShared(&stateLock);
        const bool ok = current.valid;
        if (ok) out = current;
        ReleaseSRWLockShared(&stateLock);
        return ok;
    }

    bool GetPrevious(Snapshot& out)
    {
        AcquireSRWLockShared(&stateLock);
        const bool ok = havePrevious && previous.valid;
        if (ok) out = previous;
        ReleaseSRWLockShared(&stateLock);
        return ok;
    }

    PublishCounters TakePublishCounters()
    {
        PublishCounters out{};
        out.calls = publishCalls.exchange(0, std::memory_order_relaxed);
        out.stored = publishStored.exchange(0, std::memory_order_relaxed);
        return out;
    }

    uint64_t FrameIndex()
    {
        AcquireSRWLockShared(&stateLock);
        const uint64_t value = frameIndex;
        ReleaseSRWLockShared(&stateLock);
        return value;
    }
}
