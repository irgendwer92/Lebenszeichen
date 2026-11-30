package io.github.irgendwer92.lebenszeichen.droid

import android.annotation.SuppressLint
import android.bluetooth.BluetoothDevice
import android.bluetooth.BluetoothGatt
import android.bluetooth.BluetoothGattCallback
import android.bluetooth.BluetoothGattCharacteristic
import android.bluetooth.BluetoothGattDescriptor
import android.bluetooth.BluetoothManager
import android.bluetooth.BluetoothProfile
import android.bluetooth.le.ScanCallback
import android.bluetooth.le.ScanFilter
import android.bluetooth.le.ScanResult
import android.bluetooth.le.ScanSettings
import android.content.Context
import android.os.Build
import android.os.Handler
import android.os.Looper
import android.os.ParcelUuid
import java.util.UUID
import java.util.concurrent.LinkedBlockingQueue
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicReference

/**
 * Carries the bytes of the satellite setup over Bluetooth LE
 * (`wire-format.md`, "Setup over BLE"). Nothing here understands them: the
 * session, its keys and the fragments live in Rust (`ble.rs`); the window
 * passes the bytes between both as hex.
 *
 * One connection at a time. The calls block, so the plugin runs them on a
 * thread of their own; the callbacks of Android arrive on its binder threads
 * and only fill queues.
 */
@SuppressLint("MissingPermission") // checked by the plugin before every call
object SatelliteBle {
    private val SERVICE = UUID.fromString("4f95136e-a776-489b-8e01-42757edbd79c")
    private val RX = UUID.fromString("4f95136e-a776-489b-8e01-42757edbd79d")
    private val TX = UUID.fromString("4f95136e-a776-489b-8e01-42757edbd79e")
    private val CCCD = UUID.fromString("00002902-0000-1000-8000-00805f9b34fb")

    class Failure(message: String) : Exception(message)

    data class Found(val name: String, val address: String)

    /** Something the connection reports: a notification, or its end. */
    private sealed interface Item {
        class Data(val bytes: ByteArray) : Item

        object Closed : Item
    }

    @Volatile private var gatt: BluetoothGatt? = null

    @Volatile private var rx: BluetoothGattCharacteristic? = null

    @Volatile private var mtu = 23
    private val incoming = LinkedBlockingQueue<Item>()

    /** Steps of setting up the connection and the result of each write. */
    private val steps = LinkedBlockingQueue<Int>()

    private const val STEP_CONNECTED = 1
    private const val STEP_MTU = 2
    private const val STEP_SERVICES = 3
    private const val STEP_SUBSCRIBED = 4
    private const val STEP_WRITTEN = 5
    private const val STEP_FAILED = -1

    private fun manager(context: Context) = context.getSystemService(Context.BLUETOOTH_SERVICE) as BluetoothManager

    fun enabled(context: Context): Boolean = manager(context).adapter?.isEnabled == true

    /** Satellites in setup mode nearby, after [millis] of scanning. */
    fun scan(context: Context, millis: Long): List<Found> {
        val scanner = manager(context).adapter?.bluetoothLeScanner ?: throw Failure("no Bluetooth LE")
        val found = LinkedHashMap<String, Found>()
        val callback =
            object : ScanCallback() {
                override fun onScanResult(callbackType: Int, result: ScanResult) {
                    val name = result.scanRecord?.deviceName ?: result.device.name ?: result.device.address
                    synchronized(found) { found[result.device.address] = Found(name, result.device.address) }
                }
            }
        val filter = ScanFilter.Builder().setServiceUuid(ParcelUuid(SERVICE)).build()
        val settings = ScanSettings.Builder().setScanMode(ScanSettings.SCAN_MODE_LOW_LATENCY).build()
        scanner.startScan(listOf(filter), settings, callback)
        try {
            Thread.sleep(millis)
        } finally {
            scanner.stopScan(callback)
        }
        return synchronized(found) { found.values.toList() }
    }

    private val callback =
        object : BluetoothGattCallback() {
            override fun onConnectionStateChange(g: BluetoothGatt, status: Int, newState: Int) {
                if (newState == BluetoothProfile.STATE_CONNECTED && status == BluetoothGatt.GATT_SUCCESS) {
                    steps.put(STEP_CONNECTED)
                } else if (newState == BluetoothProfile.STATE_DISCONNECTED) {
                    steps.put(STEP_FAILED)
                    incoming.put(Item.Closed)
                }
            }

            override fun onMtuChanged(g: BluetoothGatt, value: Int, status: Int) {
                if (status == BluetoothGatt.GATT_SUCCESS) mtu = value
                steps.put(STEP_MTU)
            }

            override fun onServicesDiscovered(g: BluetoothGatt, status: Int) {
                steps.put(if (status == BluetoothGatt.GATT_SUCCESS) STEP_SERVICES else STEP_FAILED)
            }

            override fun onDescriptorWrite(g: BluetoothGatt, d: BluetoothGattDescriptor, status: Int) {
                steps.put(if (status == BluetoothGatt.GATT_SUCCESS) STEP_SUBSCRIBED else STEP_FAILED)
            }

            override fun onCharacteristicWrite(g: BluetoothGatt, c: BluetoothGattCharacteristic, status: Int) {
                steps.put(if (status == BluetoothGatt.GATT_SUCCESS) STEP_WRITTEN else STEP_FAILED)
            }

            // Android 13 and later.
            override fun onCharacteristicChanged(g: BluetoothGatt, c: BluetoothGattCharacteristic, value: ByteArray) {
                if (c.uuid == TX) incoming.put(Item.Data(value.copyOf()))
            }

            // Before Android 13.
            @Deprecated("Deprecated in Java")
            override fun onCharacteristicChanged(g: BluetoothGatt, c: BluetoothGattCharacteristic) {
                if (Build.VERSION.SDK_INT < 33 && c.uuid == TX) {
                    @Suppress("DEPRECATION")
                    incoming.put(Item.Data(c.value.copyOf()))
                }
            }
        }

    private fun await(wanted: Int, seconds: Long) {
        val step = steps.poll(seconds, TimeUnit.SECONDS) ?: throw Failure("timeout")
        if (step != wanted) throw Failure("step $step instead of $wanted")
    }

    /** Connects, asks for a large MTU and subscribes; returns the MTU. */
    fun connect(context: Context, address: String): Int {
        close()
        steps.clear()
        incoming.clear()
        mtu = 23
        val device: BluetoothDevice = manager(context).adapter.getRemoteDevice(address)
        val main = Handler(Looper.getMainLooper())
        val g = AtomicReference<BluetoothGatt?>()
        main.post { g.set(device.connectGatt(context, false, callback, BluetoothDevice.TRANSPORT_LE)) }
        try {
            await(STEP_CONNECTED, 20)
            val gatt = g.get() ?: throw Failure("no connection")
            this.gatt = gatt
            gatt.requestMtu(517)
            await(STEP_MTU, 10)
            if (!gatt.discoverServices()) throw Failure("discovery")
            await(STEP_SERVICES, 15)
            val service = gatt.getService(SERVICE) ?: throw Failure("not a satellite")
            val tx = service.getCharacteristic(TX) ?: throw Failure("not a satellite")
            rx = service.getCharacteristic(RX) ?: throw Failure("not a satellite")
            gatt.setCharacteristicNotification(tx, true)
            val cccd = tx.getDescriptor(CCCD) ?: throw Failure("not a satellite")
            val on = BluetoothGattDescriptor.ENABLE_NOTIFICATION_VALUE
            if (Build.VERSION.SDK_INT >= 33) {
                gatt.writeDescriptor(cccd, on)
            } else {
                @Suppress("DEPRECATION")
                cccd.value = on
                @Suppress("DEPRECATION")
                gatt.writeDescriptor(cccd)
            }
            await(STEP_SUBSCRIBED, 10)
            return mtu
        } catch (e: Exception) {
            if (this.gatt == null) this.gatt = g.get()
            close()
            throw e
        }
    }

    /** Writes one fragment, with response, and waits for it. */
    fun write(bytes: ByteArray) {
        val gatt = gatt ?: throw Failure("not connected")
        val rx = rx ?: throw Failure("not connected")
        val type = BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT
        if (Build.VERSION.SDK_INT >= 33) {
            val r = gatt.writeCharacteristic(rx, bytes, type)
            if (r != 0) throw Failure("write $r")
        } else {
            @Suppress("DEPRECATION")
            rx.value = bytes
            rx.writeType = type
            @Suppress("DEPRECATION")
            if (!gatt.writeCharacteristic(rx)) throw Failure("write")
        }
        await(STEP_WRITTEN, 10)
    }

    /** The next notification; null after [millis] without one. Throws once the connection is closed. */
    fun receive(millis: Long): ByteArray? =
        when (val item = incoming.poll(millis, TimeUnit.MILLISECONDS)) {
            null -> null
            is Item.Data -> item.bytes
            Item.Closed -> {
                incoming.put(Item.Closed)
                throw Failure("closed")
            }
        }

    fun close() {
        gatt?.let {
            it.disconnect()
            it.close()
        }
        gatt = null
        rx = null
    }

    fun hex(bytes: ByteArray): String = bytes.joinToString("") { "%02x".format(it) }

    fun unhex(text: String): ByteArray = ByteArray(text.length / 2) { text.substring(2 * it, 2 * it + 2).toInt(16).toByte() }
}
