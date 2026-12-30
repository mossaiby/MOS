# Notes for AI coding sessions

- **Keep the feature list current.** `README.md` has a "Features" section. When a commit adds,
  removes or changes a user-visible feature (a driver, file system, system call family, tool,
  application or platform), update that section in the same commit. Update the ROADMAP.md phase
  table as before. Claim only what is committed and tested.
- Screenshots in `docs/images/` (`login.png`, `desktop.png`, `apps.png`, `gcc.png`, `splash.png`) are 1024x768 captures of
  the x86_64-pc image in QEMU. Retake them when the desktop's look changes noticeably. `gcc.png` (`g++ -v`
  in a terminal) needs a `make GCC=1` image.
  `phone-login.png`, `phone-terminal.png` and `phone-sysinfo.png` are 720x1280 captures of the Xperia TX, taken over USB
  with `tools/mos-screenshot.ps1`.
