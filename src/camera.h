#pragma once

namespace Camera
{
    void Init();
    void Tick();

    // ---- Overlay integration -----------------------------------------------
    // Everything below only reads and writes plain floats/bools owned by the
    // camera module, so the overlay may call it from the render thread. The
    // fields are naturally aligned, races against the game thread are benign
    // (a value applies one frame late at worst). Engine-side effects (INI
    // save/reload, the time freeze) go through request flags that Tick picks
    // up on the game thread.

    enum class OverlayProfile
    {
        Gameplay = 0,
        Combat,
        Vehicle,
        Obstructed,
        KuAttack,
        Finisher,
        Count,
    };

    struct OverlayProfileValues
    {
        float FOVOffset = 0.0f;
        float DistanceOffset = 0.0f;
        float HorizontalOffset = 0.0f;
        float VerticalOffset = 0.0f;
    };

    OverlayProfileValues GetProfileValues(OverlayProfile profile);
    void SetProfileValues(OverlayProfile profile, const OverlayProfileValues& values);

    // Gameplay has no flag and always reports false.
    bool GetUseGameplayValues(OverlayProfile profile);
    void SetUseGameplayValues(OverlayProfile profile, bool value);

    // The profile currently applied to the on-screen camera as an
    // OverlayProfile index, or -1 while no gameplay camera is modified
    // (cutscenes, menus, camera adjustments disabled).
    int GetActiveProfile();

    bool IsTimeFreezeActive();

    void RequestConfigSave();
    void RequestConfigReload();
}
