package com.github.nyabanban.fuji.emulator.desktop.input

import com.github.nyabanban.fuji.emulator.api.UsbHidKeyboardPort
import com.github.nyabanban.fuji.emulator.desktop.i18n.I18n
import com.github.nyabanban.fuji.emulator.desktop.theme.UiTheme
import com.github.nyabanban.fuji.emulator.desktop.theme.UiThemeRegistry
import javafx.geometry.Insets
import javafx.geometry.Pos
import javafx.scene.Scene
import javafx.scene.control.Button
import javafx.scene.control.CheckBox
import javafx.scene.control.Label
import javafx.scene.control.TextField
import javafx.scene.layout.FlowPane
import javafx.scene.layout.HBox
import javafx.scene.layout.Priority
import javafx.scene.layout.VBox
import javafx.stage.Stage

/**
 * Compact virtual USB HID Boot Keyboard panel that injects simulated HID reports directly
 * into the SPX4 xHCI root hub port without capturing global host keyboard focus.
 */
class VirtualUsbKeyboardDialog(
    owner: Stage?,
    private val sendText: (String) -> Unit,
    private val sendKey: (usage: Int, modifier: Int) -> Unit,
    private val isAttached: () -> Boolean,
    private val setAttached: (Boolean) -> Unit,
) {
    private val stage = Stage()
    private val inputField = TextField().apply {
        id = "virtual-usb-kbd-input"
        promptText = "ls, map, ver, help ..."
        HBox.setHgrow(this, Priority.ALWAYS)
    }
    private val attachedCheck = CheckBox().apply {
        id = "virtual-usb-kbd-attached"
        textProperty().bind(I18n.bind("usb_kbd.attached"))
        isSelected = isAttached()
        setOnAction { setAttached(isSelected) }
    }
    private val statusLabel = Label().apply {
        id = "virtual-usb-kbd-status"
        styleClass += "studio-hint-text"
        isWrapText = true
    }

    init {
        if (owner != null) stage.initOwner(owner)
        stage.titleProperty().bind(I18n.bind("usb_kbd.title"))
        stage.isResizable = true

        val sendLineBtn = Button().apply {
            id = "virtual-usb-kbd-send"
            styleClass += "studio-header-btn-secondary"
            textProperty().bind(I18n.bind("usb_kbd.send_enter"))
            setOnAction { submitInput(appendEnter = true) }
        }
        val sendRawBtn = Button().apply {
            id = "virtual-usb-kbd-send-raw"
            styleClass += "studio-header-btn-secondary"
            textProperty().bind(I18n.bind("usb_kbd.send_text"))
            setOnAction { submitInput(appendEnter = false) }
        }
        inputField.setOnAction { submitInput(appendEnter = true) }

        fun keyBtn(label: String, usage: Int, mod: Int = 0): Button = Button(label).apply {
            styleClass += "studio-header-btn-secondary"
            minWidth = 44.0
            setOnAction {
                sendKey(usage, mod)
                statusLabel.text = "HID 0x${usage.toString(16).uppercase()}"
            }
        }

        val navRow = FlowPane(6.0, 6.0).apply {
            children.addAll(
                keyBtn("←", 0x50),
                keyBtn("↑", 0x52),
                keyBtn("↓", 0x51),
                keyBtn("→", 0x4F),
                keyBtn("Enter", 0x28),
                keyBtn("Esc", 0x29),
                keyBtn("Tab", 0x2B),
                keyBtn("Bksp", 0x2A),
                keyBtn("Space", 0x2C),
                keyBtn("Ctrl+C", 0x06, 0x01),
            )
        }

        val quickRow = FlowPane(6.0, 6.0).apply {
            for (cmd in listOf("help", "map", "ls", "ver", "date", "exit")) {
                children.add(Button(cmd).apply {
                    styleClass += "studio-header-btn-secondary"
                    setOnAction {
                        sendText("$cmd\n")
                        statusLabel.text = "Sent: $cmd"
                    }
                })
            }
        }

        val root = VBox(10.0).apply {
            padding = Insets(12.0)
            styleClass += "studio-panel"
            children.addAll(
                HBox(10.0, attachedCheck, statusLabel).apply { alignment = Pos.CENTER_LEFT },
                HBox(6.0, inputField, sendLineBtn, sendRawBtn).apply { alignment = Pos.CENTER_LEFT },
                navRow,
                quickRow,
            )
        }

        val scene = Scene(root, 460.0, 195.0)
        stage.scene = scene
    }

    private fun submitInput(appendEnter: Boolean) {
        val text = inputField.text.orEmpty()
        if (text.isEmpty() && !appendEnter) return
        sendText(if (appendEnter) "$text\n" else text)
        statusLabel.text = if (text.isEmpty()) "Sent: Enter" else "Sent: $text"
        inputField.clear()
        inputField.requestFocus()
    }

    fun applyUiTheme(theme: UiTheme) {
        stage.scene?.let { UiThemeRegistry.applyToScene(it, theme) }
    }

    fun show() {
        attachedCheck.isSelected = isAttached()
        stage.show()
        stage.toFront()
        inputField.requestFocus()
    }

    fun close() {
        stage.close()
    }

    companion object {
        const val HID_PORT_NAME: String = "soc-system-control.usb-hid-keyboard"

        fun findPort(finder: (String, Class<UsbHidKeyboardPort>) -> UsbHidKeyboardPort?): UsbHidKeyboardPort? =
            finder(HID_PORT_NAME, UsbHidKeyboardPort::class.java)
    }
}
