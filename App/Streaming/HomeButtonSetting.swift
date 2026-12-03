import GameController
import UIKit

enum HomeButtonSetting {
    static var isSupported: Bool {
        return false
    }

    @MainActor static var blocksApps: Bool {
        return false
    }

    @MainActor static func openSettings() {
    }
}
