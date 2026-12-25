#!/usr/bin/env python3
"""Run the EA launch preparation and local-service handlers on macOS, with a network trap and a temporary prefix."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[2]
ea = root / 'app/Madeira/SwiftEA'
library = (ea / 'EALibrary.swift').read_text()

def section(start, end):
    return library[library.index(start):library.index(end, library.index(start))]

# The game card and its deferred start must keep the user's mode through JIT preparation.
app = ea.parent
page = (app / 'BCDGamePage.swift').read_text()
store = (app / 'BCDEA/BCDLiveStoreEA.swift').read_text()
view = (app / 'ContentView.swift').read_text()
assert 'game.supportsOfflinePlay = record.supportsOfflinePlay' in store
assert 'if ea.installed[game]?.supportsOfflinePlay == true { return }' in store
assert 'if playable && game.supportsOfflinePlay' in page and 'case .playOffline: store?.actions?.playOffline(game)' in page
assert 'jitReadyForLaunch(entry: entry.id, then: { startLibraryEntry(entry, offline: offline) })' in view
assert 'preLaunch(entry, offline: offline, retry: { startLibraryEntry(entry, offline: offline) })' in view

with tempfile.TemporaryDirectory() as work:
    tmp = Path(work)
    # App-private code stays private in the app. These extensions live only in the host binary.
    api = (ea / 'EAAPI.swift').read_text() + """
extension EAAPI {
    func setTestAccount(_ local: EASession?) {
        lock.withLock { loaded = true; session = local }
    }
}
"""
    (tmp / 'API.swift').write_text(api)
    service = (ea / 'EAService.swift').read_text()
    pos = service.index('        private func answer(')
    service = service[:pos] + service[pos:].replace('        private func answer(', '        func answer(', 1)
    service += """
extension EAService {
    func testReply(_ name: String, _ context: EAServiceContext) async -> String? {
        let xml = "<LSX><Request id='1' recipient='EbisuSDK'><" + name + "/></Request></LSX>"
        let request = EALSX.request(xml)!
        return await Connection(fd: -1, number: 1, service: self).answer(request, context: context, api: api)
    }
}
"""
    (tmp / 'Service.swift').write_text(service)
    fixture = (Path(__file__).parent / 'ea-offline-host.swift').read_text()
    fixture = fixture.replace('/* installed game */', section('struct EAInstalledGame:', '@MainActor final class EALibrary:'))
    fixture = fixture.replace('/* launch preparation */',
        section('    nonisolated static let environmentNames', '    /// The session ended:'))
    (tmp / 'Host.swift').write_text(fixture)
    binary = tmp / 'check'
    subprocess.run(['xcrun', 'swiftc', '-swift-version', '5', '-parse-as-library',
                    str(tmp / 'API.swift'), str(tmp / 'Service.swift'), str(tmp / 'Host.swift'),
                    str(ea / 'EAFormats.swift'), str(ea / 'EALicense.swift'), '-o', str(binary)], check=True)
    subprocess.run([str(binary), str(tmp / 'prefix')], check=True)
