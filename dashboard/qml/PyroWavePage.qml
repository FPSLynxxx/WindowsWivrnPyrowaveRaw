pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Layouts
import QtQuick.Controls as Controls
import org.kde.kirigami as Kirigami

import io.github.wivrn.wivrn

Kirigami.ScrollablePage {
    id: pyrowavePage
    title: i18n("PyroWave (Wavelet + RAW Fovea)")

    flickable.interactive: false

    ColumnLayout {
        anchors.fill: parent

        Kirigami.FormLayout {
            Kirigami.InlineMessage {
                Layout.fillWidth: true
                text: i18n("PyroWave streams peripheral vision with ultra-low-latency Vulkan wavelets and an uncompressed bit-exact RAW fovea patch centered on live eye gaze.")
                type: Kirigami.MessageType.Information
                visible: true
            }

            Controls.CheckBox {
                id: pyrowave_enabled
                Kirigami.FormData.label: i18n("Codec:")
                text: i18n("Enable PyroWave Vulkan Wavelet encoder")
                checked: Settings.pyrowaveEnabled
            }

            Controls.CheckBox {
                id: pyrowave_tenbit
                Kirigami.FormData.label: i18n("Color depth:")
                text: i18n("10-bit (P010)")
                enabled: pyrowave_enabled.checked
                checked: Settings.tenbit
            }

            Kirigami.Separator {
                Kirigami.FormData.isSection: true
            }

            Kirigami.Heading {
                text: i18n("Hybrid RAW Fovea")
                level: 2
                type: Kirigami.Heading.Type.Primary
            }

            RowLayout {
                Kirigami.FormData.label: i18n("RAW fovea size:")
                enabled: pyrowave_enabled.checked
                Controls.Slider {
                    id: fovea_raw_size
                    Layout.fillWidth: true
                    from: 0
                    to: 1024
                    stepSize: 32
                    value: Settings.pyrowaveFoveaRawSize
                }
                Controls.Label {
                    text: fovea_raw_size.value === 0
                        ? i18n("Off")
                        : i18n("%1×%1 px", Math.round(fovea_raw_size.value))
                    Layout.preferredWidth: 85
                    Layout.alignment: Qt.AlignRight
                }
                Kirigami.ContextualHelpButton {
                    toolTipText: i18n("Size in pixels of the uncompressed bit-exact NV12/P010 fovea patch per eye (0 disables RAW fovea and uses pure PyroWave).")
                }
            }

            Controls.Label {
                Kirigami.FormData.label: i18n("Bandwidth split:")
                enabled: pyrowave_enabled.checked
                opacity: 0.85
                text: {
                    var sz = Math.round(fovea_raw_size.value);
                    var periphMbps = 150.0;
                    if (sz === 0)
                        return i18n("Periph: ~%1 Mbps (100%) | RAW Fovea: 0 Mbps (0%)", Math.round(periphMbps));
                    var bytesPerSample = pyrowave_tenbit.checked ? 2.0 : 1.0;
                    var rawMbps = (sz * sz * 1.5 * bytesPerSample * 8.0 * 2.0 * 90.0) / 1e6;
                    var totalMbps = periphMbps + rawMbps;
                    var pPct = Math.round((periphMbps / totalMbps) * 100.0);
                    var fPct = 100 - pPct;
                    return i18n("Total: ~%1 Mbps  |  Periph: ~%2 Mbps (%3%)  |  RAW Fovea: ~%4 Mbps (%5%)",
                                Math.round(totalMbps), Math.round(periphMbps), pPct, Math.round(rawMbps), fPct);
                }
            }

            Controls.CheckBox {
                id: fovea_debug_box
                Kirigami.FormData.label: i18n("Debug overlay:")
                text: i18n("Show 3 px highlight box around RAW fovea")
                enabled: pyrowave_enabled.checked && fovea_raw_size.value > 0
                checked: Settings.pyrowaveFoveaDebugBox
            }

            RowLayout {
                Kirigami.FormData.label: i18n("Feather border:")
                enabled: pyrowave_enabled.checked && fovea_raw_size.value > 0
                Controls.Slider {
                    id: fovea_feather
                    Layout.fillWidth: true
                    from: 0
                    to: 64
                    stepSize: 2
                    value: Settings.pyrowaveFoveaFeather
                }
                Controls.Label {
                    text: i18n("%1 px", Math.round(fovea_feather.value))
                    Layout.preferredWidth: 55
                    Layout.alignment: Qt.AlignRight
                }
                Kirigami.ContextualHelpButton {
                    toolTipText: i18n("C1 cosine feather border blending the RAW fovea edge smoothly into the PyroWave peripheral frame.")
                }
            }

            Kirigami.Separator {
                Kirigami.FormData.isSection: true
            }

            Kirigami.Heading {
                text: i18n("Wavelet CSF Tuning")
                level: 2
                type: Kirigami.Heading.Type.Primary
            }

            RowLayout {
                Kirigami.FormData.label: i18n("CSF Nyquist (cpd):")
                enabled: pyrowave_enabled.checked
                Controls.Slider {
                    id: cpd_nyquist
                    Layout.fillWidth: true
                    from: 4.0
                    to: 64.0
                    stepSize: 0.5
                    value: Settings.pyrowaveCpdNyquist
                }
                Controls.Label {
                    text: cpd_nyquist.value.toFixed(1)
                    Layout.preferredWidth: 55
                    Layout.alignment: Qt.AlignRight
                }
                Kirigami.ContextualHelpButton {
                    toolTipText: i18n("Angular pixel density in cycles per degree for PyroWave's perceptual Contrast Sensitivity Function (default 22.0 for VR).")
                }
            }

            RowLayout {
                Kirigami.FormData.label: i18n("Chroma CSF scale:")
                enabled: pyrowave_enabled.checked
                Controls.Slider {
                    id: chroma_cpd_scale
                    Layout.fillWidth: true
                    from: 0.5
                    to: 4.0
                    stepSize: 0.05
                    value: Settings.pyrowaveChromaCpdScale
                }
                Controls.Label {
                    text: chroma_cpd_scale.value.toFixed(2)
                    Layout.preferredWidth: 55
                    Layout.alignment: Qt.AlignRight
                }
                Kirigami.ContextualHelpButton {
                    toolTipText: i18n("Chroma high-frequency roll-off multiplier for PyroWave's CSF curve (default 1.25).")
                }
            }
        }

        Item {
            Layout.fillHeight: true
        }
    }

    footer: Controls.DialogButtonBox {
        standardButtons: Controls.DialogButtonBox.Ok | Controls.DialogButtonBox.Cancel | Controls.DialogButtonBox.Reset

        onAccepted: {
            pyrowavePage.save();
            Settings.save(WivrnServer);
            applicationWindow().pageStack.pop();
        }
        onReset: {
            Settings.reset_pyrowave_defaults();
            pyrowavePage.load();
        }
        onRejected: applicationWindow().pageStack.pop()
    }

    Component.onCompleted: {
        Settings.load(WivrnServer);
        pyrowavePage.load();
    }

    function save() {
        Settings.pyrowaveEnabled = pyrowave_enabled.checked;
        if (pyrowave_enabled.checked) {
            Settings.tenbit = pyrowave_tenbit.checked;
            Settings.pyrowaveFoveaRawSize = Math.round(fovea_raw_size.value);
            Settings.pyrowaveFoveaFeather = Math.round(fovea_feather.value);
            Settings.pyrowaveCpdNyquist = cpd_nyquist.value;
            Settings.pyrowaveChromaCpdScale = chroma_cpd_scale.value;
            Settings.pyrowaveFoveaDebugBox = fovea_debug_box.checked;
        }
    }

    function load() {
        pyrowave_enabled.checked = Settings.pyrowaveEnabled;
        pyrowave_tenbit.checked = Settings.tenbit;
        fovea_raw_size.value = Settings.pyrowaveFoveaRawSize;
        fovea_feather.value = Settings.pyrowaveFoveaFeather;
        cpd_nyquist.value = Settings.pyrowaveCpdNyquist;
        chroma_cpd_scale.value = Settings.pyrowaveChromaCpdScale;
        fovea_debug_box.checked = Settings.pyrowaveFoveaDebugBox;
    }

    Shortcut {
        sequences: [StandardKey.Cancel]
        onActivated: {
            if (isCurrentPage)
                applicationWindow().pageStack.pop();
        }
    }
}
