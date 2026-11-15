// Initialisation of optional subsystems started after the root file system is mounted.
// Each later phase (input, GUI, network) adds its init call here.
namespace kern {
void subsystems_late_init() {}
} // namespace kern
