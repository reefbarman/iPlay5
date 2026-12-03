import Foundation
import ChiakiKit

struct PSNDevice: Identifiable, Sendable {
    let name: String
    let uid: String
    let ps5: Bool
    let remotePlayEnabled: Bool

    var id: String { uid }
}

enum PSNDiscovery {
    static func decodeUID(_ string: String) -> [UInt8]? {
        let hex = Array(string.utf8)
        guard hex.count == 64 else { return nil }
        var bytes: [UInt8] = []
        bytes.reserveCapacity(32)
        for i in stride(from: 0, to: hex.count, by: 2) {
            guard let high = hexNibble(hex[i]), let low = hexNibble(hex[i + 1]) else { return nil }
            bytes.append(high << 4 | low)
        }
        return bytes
    }

    private static func hexNibble(_ value: UInt8) -> UInt8? {
        switch value {
        case 48...57: value - 48
        case 65...70: value - 55
        case 97...102: value - 87
        default: nil
        }
    }

    private final class DeviceBuffer {
        var devices: [PSNDevice] = []
    }

    static func discover(
        token: String,
        ps5: Bool = true
    ) async throws -> [PSNDevice] {
        try await withCheckedThrowingContinuation { continuation in
            DispatchQueue.global(qos: .userInitiated).async {
                guard ck_psn_available() else {
                    continuation.resume(
                        throwing: PSNAuth.Failure.badResponse(
                            "PSN transport unavailable."
                        )
                    )
                    return
                }

                let buffer = DeviceBuffer()
                let ref = Unmanaged.passRetained(buffer)
                defer { ref.release() }

                let result = token.withCString { accessToken in
                    ck_psn_list_devices(
                        accessToken,
                        ps5,
                        { user, name, uid, isPS5, enabled in
                            guard let user, let name, let uid else {
                                return
                            }

                            let buffer = Unmanaged<DeviceBuffer>
                                .fromOpaque(user)
                                .takeUnretainedValue()

                            buffer.devices.append(
                                PSNDevice(
                                    name: String(cString: name),
                                    uid: String(cString: uid),
                                    ps5: isPS5,
                                    remotePlayEnabled: enabled
                                )
                            )
                        },
                        ref.toOpaque()
                    )
                }

                if result == 0 {
                    continuation.resume(returning: buffer.devices)
                } else {
                    continuation.resume(
                        throwing: PSNAuth.Failure.badResponse(
                            "PSN discovery failed (\(result))."
                        )
                    )
                }
            }
        }
    }
}
