// Host-only fixtures. No game binaries, installed licences or keychain entries are used.
import Foundation

/* installed game */

struct LibraryEntry { let id = UUID() }
enum BCDEAMachine {
    static let classicEDXBits: UInt32 = 0
    static func choice(for entry: LibraryEntry) -> (vendor: UInt16, device: UInt16, avx: Bool, classicCPUID: Bool) {
        (0, 0, false, false)
    }
}
class LogStore {
    static let shared = LogStore()
    func log(_ text: String) {}
}
final class CapturingService {
    var context: EAServiceContext?
    func start(_ context: EAServiceContext) throws { self.context = context }
}
final class NetworkTrap: URLProtocol {
    static let lock = NSLock()
    private static var sends = 0
    static var count: Int { lock.withLock { sends } }
    override class func canInit(with request: URLRequest) -> Bool { true }
    override class func canonicalRequest(for request: URLRequest) -> URLRequest { request }
    override func startLoading() {
        Self.lock.withLock { Self.sends += 1 }
        client?.urlProtocol(self, didFailWithError: URLError(.notConnectedToInternet))
    }
    override func stopLoading() {}
}

final class LaunchHost {
    static let enabled = true
    static var drive: URL { URL(fileURLWithPath: CommandLine.arguments[1]) }
    let service = CapturingService()
    let api: EAAPI
    var installed: [String: EAInstalledGame] = [:]
    var downloads: [String: Bool] = [:]
    var environmentSet = false
    var launched: String?
    init(_ api: EAAPI) { self.api = api }
    func startTimer() {}
    static func writeRegistry(_ record: EAInstalledGame) {}
    func handle(_ error: Error, context: String, report: Bool) {}
    /* launch preparation */
}

@main enum OfflineTest {
    static func main() async throws {
        let config = URLSessionConfiguration.ephemeral
        config.protocolClasses = [NetworkTrap.self]
        let api = EAAPI(configuration: config)
        let account = EASession(userID: "test-account", personaID: "", displayName: "Test",
                                accessToken: "test-only", accessExpires: .distantPast, refreshToken: "test-only")
        api.setTestAccount(account)
        let host = LaunchHost(api)
        let entry = LibraryEntry()
        let record = EAInstalledGame(offerID: "offer", title: "Titanfall 2", folder: "Game", buildID: "", version: "",
                                     contentID: "test-game", multiplayerID: "", launchExe: "Titanfall2.exe",
                                     arguments: "", installBytes: 0, entryID: entry.id)
        host.installed["offer"] = record
        let core = LaunchHost.drive.appendingPathComponent("Game/Core")
        try FileManager.default.createDirectory(at: core, withIntermediateDirectories: true)
        let profile = EAHardware.profile(drive: LaunchHost.drive, gpuVendor: 0, gpuDevice: 0, avx: false)
        let (hash, _) = profile.machineHash(version: 1)
        func writeFixture(user: String = "test-account", fingerprint: String? = nil,
                          content: String = "test-game", age: TimeInterval = 60) throws {
            let time = EAClock.utcText(Date().addingTimeInterval(-age))
            let xml = "<License><UserId>\(user)</UserId><ContentId>\(content)</ContentId><MachineHash>\(fingerprint ?? hash)</MachineHash><StartTime>\(time)</StartTime></License>"
            // Deliberately unsigned fixture; the test measures I/O, not publisher authentication.
            try EALicense.save(xml: xml, signature: "UNIT-TEST-ONLY", contentID: record.contentID,
                               decodeSignature: false, drive: LaunchHost.drive)
        }
        func mustDecline() async throws {
            host.service.context = nil
            do {
                try await host.prepareLaunch(entry, id: "offer", offline: true)
                fatalError("invalid state launched")
            } catch EAAPIError.offlineUnavailable {}
            precondition(host.service.context == nil && NetworkTrap.count == 0)
        }

        try await mustDecline()
        try writeFixture()
        let file = EALicense.folder(drive: LaunchHost.drive).appendingPathComponent("test-game.dlf")
        let bytes = try Data(contentsOf: file)
        setenv("EAAccessTokenJWS", "old-online-session", 1)
        try await host.prepareLaunch(entry, id: "offer", offline: true)
        let offline = host.service.context!
        precondition(offline.offline && NetworkTrap.count == 0)
        precondition(getenv("EAAccessTokenJWS") == nil && getenv("EALaunchUserAuthToken") == nil)
        precondition(String(cString: getenv("EALaunchOfflineMode")) == "true")
        let after = try Data(contentsOf: file)
        precondition(bytes == after)
        print("PASS offline launch from the primary local licence: 0 outbound HTTP requests; file unchanged")
        let service = EAService(api: api)
        for (request, expected) in [("GetConfig", "GetConfigResponse"), ("GetProfile", "GetProfileResponse"),
                                    ("GetInternetConnectedState", "connected=\"0\""), ("GetAuthCode", "value=\"\""),
                                    ("RequestLicense", "License=\"\""), ("QueryEntitlements", "QueryEntitlementsResponse"),
                                    ("GetAllGameInfo", "Offline"), ("UnknownFutureRequest", "Offline")] {
            let reply = await service.testReply(request, offline)
            precondition(reply?.contains(expected) == true && NetworkTrap.count == 0, request)
        }
        print("PASS local service: 0 outbound HTTP requests, no online credentials or licence issued")
        try FileManager.default.removeItem(at: file)  // cached twin alone cannot authorise the launcher
        try await mustDecline()
        try writeFixture(user: "another-account"); try await mustDecline()
        try writeFixture(content: "another-game"); try await mustDecline()
        try writeFixture(fingerprint: "another-machine"); try await mustDecline()
        try writeFixture(age: EALicense.renewAfter + 60); try await mustDecline()
        try writeFixture(age: -3600); try await mustDecline()
        try writeFixture()
        host.installed["offer"]?.launchExe = "Other.exe"; try await mustDecline()
        host.installed["offer"] = record
        api.setTestAccount(nil); try await mustDecline()
        api.setTestAccount(account)
        print("PASS missing, cached-only, expired, future, mismatched and signed-out states: 0 requests")
        do { try await host.prepareLaunch(entry, id: "offer") } catch {}
        precondition(NetworkTrap.count > 0)
        print("PASS online control: the test transport intercepted a request without contacting EA")
    }
}
