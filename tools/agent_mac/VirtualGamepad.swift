import Foundation
import CoreHID

@available(macOS 15.0, *)
private actor GamepadReports: HIDVirtualDeviceDelegate {
    private let feedback: (Data) -> Void
    private var current = Data(repeating: 0, count: 15)

    init(feedback: @escaping (Data) -> Void) {
        self.feedback = feedback
        current[2] = 8
    }

    func hidVirtualDevice(_ device: HIDVirtualDevice, receivedSetReportRequestOfType type: HIDReportType,
                          id: HIDReportID?, data: Data) async throws {
        guard type == .output, data.count == 8 else { throw POSIXError(.ENOTSUP) }
        feedback(data)
    }

    func hidVirtualDevice(_ device: HIDVirtualDevice, receivedGetReportRequestOfType type: HIDReportType,
                          id: HIDReportID?, maxSize: Int) async throws -> Data {
        guard type == .input, maxSize >= current.count else { throw POSIXError(.EINVAL) }
        return current
    }

    func update(_ report: Data) {
        current = report
    }
}

@available(macOS 15.0, *)
@objc(ASBVirtualGamepad)
final class VirtualGamepad: NSObject {
    private static let descriptor = Data([
        0x05,0x01,0x09,0x05,0xa1,0x01,
        0x05,0x09,0x19,0x01,0x29,0x0c,0x15,0x00,0x25,0x01,0x75,0x01,0x95,0x0c,0x81,0x02,
        0x75,0x04,0x95,0x01,0x81,0x03,
        0x05,0x01,0x09,0x39,0x25,0x07,0x46,0x3b,0x01,0x65,0x14,0x81,0x42,0x81,0x03,
        0x65,0x00,0x45,0x00,0x09,0x30,0x09,0x31,0x09,0x33,0x09,0x34,
        0x16,0x00,0x80,0x26,0xff,0x7f,0x75,0x10,0x95,0x04,0x81,0x02,
        0x09,0x32,0x09,0x35,0x15,0x00,0x26,0xff,0x03,0x95,0x02,0x81,0x02,
        0x06,0x00,0xff,0x19,0x01,0x29,0x08,0x26,0xff,0x00,0x75,0x08,0x95,0x08,0x91,0x02,
        0xc0
    ])
    private let device: HIDVirtualDevice
    private let reports: GamepadReports
    private var activated = false

    @objc(initWithSlot:feedback:)
    init?(slot: UInt32, feedback: @escaping (Data) -> Void) {
        let identity = "AppSandbox-Gamepad-\(slot)"
        let properties = HIDVirtualDevice.Properties(descriptor: Self.descriptor, vendorID: 0,
            productID: 0x4153, product: "App Sandbox Virtual Gamepad", manufacturer: "App Sandbox",
            serialNumber: identity, uniqueID: identity, locationID: UInt64(slot + 1))
        guard let device = HIDVirtualDevice(properties: properties) else { return nil }
        self.device = device
        reports = GamepadReports(feedback: feedback)
        super.init()
    }

    @objc(submit:completion:)
    func submit(_ data: Data, completion: @escaping (Bool) -> Void) {
        let start = !activated
        activated = true
        Task {
            if start { await device.activate(delegate: reports) }
            await reports.update(data)
            do {
                try await device.dispatchInputReport(data: data, timestamp: SuspendingClock.now)
                completion(true)
            } catch {
                completion(false)
            }
        }
    }
}
