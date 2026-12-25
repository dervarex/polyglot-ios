import SwiftUI
import UIKit
import SwiftTerm

/// A session's SwiftTerm view and its delegate: keys go to the program's terminal, size changes to lxl's.
@MainActor
final class TerminalHost: NSObject, TerminalViewDelegate {
    let view: TerminalView
    weak var session: TerminalSession?

    init(session: TerminalSession) {
        self.session = session
        view = TerminalView(frame: CGRect(x: 0, y: 0, width: 800, height: 300), font: .monospacedSystemFont(ofSize: 13, weight: .regular))
        super.init()
        view.terminalDelegate = self
        view.optionAsMetaKey = true
        view.backgroundColor = .clear
        view.nativeBackgroundColor = UIColor { $0.userInterfaceStyle == .dark ? UIColor(hex: 0x0D1117) : UIColor(hex: 0xFBFBFD) }
        view.nativeForegroundColor = UIColor { $0.userInterfaceStyle == .dark ? UIColor(hex: 0xE6EDF3) : UIColor(hex: 0x1F2328) }
        view.caretColor = .systemBlue
    }

    func feed(_ bytes: [UInt8]) { view.feed(byteArray: bytes[...]) }

    func setFont(size: CGFloat) {
        if view.font.pointSize != size { view.font = .monospacedSystemFont(ofSize: size, weight: .regular) }
    }

    // TerminalViewDelegate. SwiftTerm calls it on the main thread; nonisolated because the protocol is
    // @MainActor only in SwiftTerm releases after 1.18 (pinned to 1.18.0, see docs/build.md).
    nonisolated func send(source: TerminalView, data: ArraySlice<UInt8>) {
        let bytes = Array(data)
        MainActor.assumeIsolated { session?.process?.send(bytes) }
    }
    nonisolated func sizeChanged(source: TerminalView, newCols: Int, newRows: Int) {
        MainActor.assumeIsolated { session?.process?.resize(rows: newRows, cols: newCols) }
    }
    nonisolated func setTerminalTitle(source: TerminalView, title: String) {}
    nonisolated func hostCurrentDirectoryUpdate(source: TerminalView, directory: String?) {}
    nonisolated func scrolled(source: TerminalView, position: Double) {}
    nonisolated func rangeChanged(source: TerminalView, startY: Int, endY: Int) {}
    nonisolated func requestOpenLink(source: TerminalView, link: String, params: [String: String]) {
        guard let url = URL(string: link), ["http", "https"].contains(url.scheme ?? "") else { return }
        MainActor.assumeIsolated { UIApplication.shared.open(url) }
    }
    nonisolated func clipboardCopy(source: TerminalView, content: Data) {
        guard let s = String(data: content, encoding: .utf8) else { return }
        MainActor.assumeIsolated { UIPasteboard.general.string = s }
    }
}

struct TerminalPanelView: UIViewRepresentable {
    let session: TerminalSession
    let fontSize: CGFloat

    func makeUIView(context: Context) -> UIView {
        let box = UIView()
        box.backgroundColor = .clear
        attach(to: box)
        return box
    }

    func updateUIView(_ box: UIView, context: Context) {
        if session.host.view.superview !== box { box.subviews.forEach { $0.removeFromSuperview() }; attach(to: box) }
        session.host.setFont(size: fontSize)
    }

    private func attach(to box: UIView) {
        let v = session.host.view
        v.removeFromSuperview()
        v.translatesAutoresizingMaskIntoConstraints = false
        box.addSubview(v)
        NSLayoutConstraint.activate([
            v.leadingAnchor.constraint(equalTo: box.leadingAnchor, constant: 6), v.trailingAnchor.constraint(equalTo: box.trailingAnchor),
            v.topAnchor.constraint(equalTo: box.topAnchor, constant: 4), v.bottomAnchor.constraint(equalTo: box.bottomAnchor),
        ])
        if session.running && session.action == nil { DispatchQueue.main.async { _ = v.becomeFirstResponder() } }
    }
}
