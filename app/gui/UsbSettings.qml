import QtQuick 2.9
import QtQuick.Controls 2.2

import ComputerManager 1.0
import SdlGamepadKeyNavigation 1.0
import SystemProperties 1.0

Loader {
    active: !!usbSettings
    visible: active
    sourceComponent: GroupBox {
        id: usbSettingsGroupBox
        padding: 12
        title: "<font color=\"skyblue\">" + qsTr("USB Settings") + "</font>"
        font.pointSize: 12
        property var hosts: []
        property var selected: usbSettings.selectedDevices
        property var devices: {
            var result = (usbSettings.snapshot.physical || []).filter(function(device) { return device.selectable === true })
            // Keep disconnected selections so users can remove them.
            for (var i = 0; i < selected.length; ++i) {
                if (!contains(result, selected[i])) result.push(selected[i])
            }
            return result
        }
        function contains(list, device) {
            for (var i = 0; i < list.length; ++i) {
                if ((device.storage || list[i].storage) && device.registry !== list[i].registry) continue
                if (device.id && list[i].id === device.id &&
                    list[i].vendor === device.vendor && list[i].product === device.product) return true
            }
            return false
        }
        function isSelectable(device) {
            var physical = usbSettings.snapshot.physical || []
            for (var i = 0; i < physical.length; ++i) {
                if (contains([physical[i]], device)) return physical[i].selectable === true
            }
            return false
        }
        property bool hasStorage: selected.some(function(device) { return device.storage === true })
        function refresh() {
            hosts = ComputerManager.usbHosts()
            usbSettings.refresh()
        }
        function capabilityMessage() {
            var unsupported = []
            for (var i = 0; i < hosts.length; ++i) {
                if (hosts[i].online) {
                    if (!hosts[i].usbSupported) unsupported.push(hosts[i].name)
                }
            }
            if (unsupported.length) return qsTr("USB forwarding unavailable on %1.").arg(unsupported.join(", "))
            return ""
        }
        Component.onCompleted: refresh()
        Timer {
            interval: 5000
            repeat: true
            running: usbSettingsGroupBox.visible
            onTriggered: usbSettingsGroupBox.refresh()
        }
        Column {
            anchors.fill: parent
            spacing: 5
            CheckBox {
                objectName: "usbFeatureEnabled"
                text: qsTr("Enable USB forwarding")
                checked: usbSettings.enabled
                onClicked: {
                    usbSettings.enabled = checked
                    checked = Qt.binding(function() { return usbSettings.enabled })
                }
                hoverEnabled: true
                ToolTip.delay: 1000
                ToolTip.timeout: 10000
                ToolTip.visible: hovered
                ToolTip.text: qsTr("Use selected USB devices on your host while streaming. Only non-storage devices are remembered on their USB port. Devices may be unavailable locally.")
                Accessible.name: text
                Accessible.description: ToolTip.text
            }
            Label {
                objectName: "usbStorageNotice"
                width: parent.width
                visible: usbSettingsGroupBox.hasStorage
                wrapMode: Text.Wrap
                text: qsTr("Storage is for the next stream only. Enable storage requests on the host. Close local files before sharing, then eject the drive on the host before disconnecting.")
            }
            ComboBox {
                id: devicePicker
                objectName: "usbDevicePicker"
                width: parent.width
                enabled: usbSettings.enabled && usbSettingsGroupBox.devices.length > 0
                model: usbSettingsGroupBox.devices
                textRole: "name"
                displayText: usbSettingsGroupBox.selected.length === 0 ? qsTr("Select USB devices") :
                             usbSettingsGroupBox.selected.length === 1 ? (usbSettingsGroupBox.selected[0].name || qsTr("USB device")) :
                             qsTr("%n devices selected", "", usbSettingsGroupBox.selected.length)
                Accessible.name: qsTr("USB devices")
                onEnabledChanged: if (!enabled) popup.close()

                popup.onAboutToShow: {
                    SdlGamepadKeyNavigation.setUiNavMode(false)
                    if (SystemProperties.usesMaterial3Theme) popup.background.color = "#424242"
                }
                popup.onAboutToHide: SdlGamepadKeyNavigation.setUiNavMode(true)
                popup.onOpened: {
                    deviceList.currentIndex = 0
                    deviceList.forceActiveFocus()
                }
                popup.onClosed: devicePicker.forceActiveFocus()

                // Allow multiple choices without closing the dropdown.
                popup.contentItem: ListView {
                    id: deviceList
                    objectName: "usbDeviceChoices"
                    implicitHeight: Math.min(contentHeight, 300)
                    clip: true
                    model: usbSettingsGroupBox.devices
                    keyNavigationEnabled: true
                    keyNavigationWraps: true
                    highlightMoveDuration: 0
                    ScrollIndicator.vertical: ScrollIndicator {}
                    function toggleCurrent() {
                        if (currentItem && currentItem.enabled) currentItem.toggleDevice()
                    }
                    Keys.onSpacePressed: toggleCurrent()
                    Keys.onReturnPressed: toggleCurrent()
                    Keys.onEnterPressed: toggleCurrent()
                    Keys.onEscapePressed: devicePicker.popup.close()
                    delegate: CheckDelegate {
                        width: deviceList.width
                        objectName: "usbDevice-" + modelData.registry
                        text: (modelData.name || qsTr("USB device")) +
                              (modelData.storage ? qsTr(" — storage, next stream only") : "") +
                              (!usbSettingsGroupBox.contains(usbSettings.snapshot.physical || [], modelData) ? qsTr(" — disconnected") :
                               !usbSettingsGroupBox.isSelectable(modelData) ? qsTr(" — unavailable") : "")
                        checked: usbSettingsGroupBox.contains(usbSettingsGroupBox.selected, modelData)
                        enabled: !usbSettings.busy && (checked || (usbSettingsGroupBox.selected.length < usbSettings.maxDevices &&
                                 (!modelData.storage || !usbSettingsGroupBox.hasStorage)))
                        highlighted: ListView.isCurrentItem
                        function toggleDevice() {
                            var device = modelData
                            var allowed = !usbSettingsGroupBox.contains(usbSettingsGroupBox.selected, device)
                            deviceList.currentIndex = index
                            deviceList.forceActiveFocus()
                            checked = Qt.binding(function() { return usbSettingsGroupBox.contains(usbSettingsGroupBox.selected, modelData) })
                            // This call may remove the delegate.
                            usbSettings.setDeviceAllowed(device, allowed)
                        }
                        onClicked: toggleDevice()
                        Accessible.name: text
                        hoverEnabled: true
                        ToolTip.delay: 1000
                        ToolTip.timeout: 10000
                        ToolTip.text: (modelData.name || qsTr("USB device")) + " (" + Number(modelData.vendor).toString(16) + ":" + Number(modelData.product).toString(16) + ")\n\n" +
                                      qsTr("Changes apply to the next stream. Select again after reconnecting this device.")
                        ToolTip.visible: hovered
                        Accessible.description: ToolTip.text
                    }
                }
            }
            Label {
                objectName: "usbInventoryStatus"
                visible: !!usbSettings.snapshot.inventoryError || usbSettingsGroupBox.devices.length === 0
                width: parent.width
                text: {
                    const snapshot = usbSettings.snapshot
                    if (snapshot.needsUpdate) return qsTr("Incompatible USB library.")
                    if (snapshot.inventoryError) return qsTr("Couldn't read USB devices.")
                    if (!snapshot.inventoryReady) return qsTr("Looking for USB devices…")
                    if ((snapshot.physical || []).length) return qsTr("No compatible USB devices.")
                    return qsTr("No USB devices connected.")
                }
                wrapMode: Text.Wrap
                MouseArea {
                    id: inventoryHover
                    anchors.fill: parent
                    hoverEnabled: true
                    acceptedButtons: Qt.NoButton
                }
                ToolTip.delay: 1000
                ToolTip.timeout: 10000
                ToolTip.visible: inventoryHover.containsMouse && !!usbSettings.snapshot.inventoryError
                ToolTip.text: usbSettings.snapshot.inventoryError || ""
                Accessible.description: ToolTip.text
            }
            Label {
                width: parent.width
                visible: text.length > 0
                text: {
                    const message = usbSettingsGroupBox.capabilityMessage()
                    if (message) return message
                    if (usbSettings.lastStreamError) return qsTr("USB forwarding unavailable.")
                    if (usbSettings.errorMessage && !usbSettings.snapshot.inventoryError)
                        return qsTr("USB device unavailable.")
                    return ""
                }
                textFormat: Text.PlainText
                wrapMode: Text.Wrap
                MouseArea {
                    id: statusHover
                    anchors.fill: parent
                    hoverEnabled: true
                    acceptedButtons: Qt.NoButton
                }
                ToolTip.delay: 1000
                ToolTip.timeout: 10000
                ToolTip.visible: statusHover.containsMouse
                ToolTip.text: usbSettingsGroupBox.capabilityMessage() ?
                                  qsTr("This host does not support USB forwarding.") :
                                  (usbSettings.lastStreamError || usbSettings.errorMessage)
                Accessible.description: ToolTip.text
            }
        }
    }
}
