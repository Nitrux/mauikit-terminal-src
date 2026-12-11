# MauiKit Terminal

![maui_logo_current](https://nxos.org/wp-content/uploads/2019/10/maui_project_logo-min.png)

_Terminal integration and UI components for MauiKit applications._

Terminal emulation uses libghostty-vt 1.0.2 or newer. Install `libghostty-vt-dev` before configuring the build. The existing Terminal QML control, keyboard schemes, selection/search, color schemes, and bounded or file-backed unlimited history remain provided by MauiKit Terminal. Station and Index use the backend through this control without application changes.

With `BUILD_TESTING` enabled, the `ghosttyemulationtest` CTest target checks the backend adapter, Unicode text, scrollback, selection, resizing, and terminal input/output modes.

# Issues

If you find problems with the contents of this repository, please create an issue and use the **🐞 Bug report** template.

## Submitting a bug report

Before submitting a bug, you should look at the [existing bug reports](https://github.com/Nitrux/mauikit-terminal-src/issues) to verify that no one has reported the bug already.

©2026 Nitrux Latinoamericana S.C.
