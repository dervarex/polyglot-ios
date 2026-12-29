import SwiftUI

/// Settings → Self-Test: choose languages, start, watch the steps, share the report (Model/SelfTestRunner.swift).
struct SelfTestView: View {
    @Environment(AppModel.self) private var app
    @State private var chosen: Set<String> = []
    @State private var confirmDiscard = false

    var body: some View {
        let t = app.selfTest!
        Form {
            Section {
                Text("Installs the languages you choose, then builds, runs and tests a project of each, checks that errors name their line, and starts each language server, as the tests on the Mac do. Keep Polyglot in front while it runs; the screen stays on.")
                Text("When it needs a relaunch, close Polyglot and open it again through StikDebug: it goes on by itself. At the end, share the report.")
                    .foregroundStyle(.secondary)
            }
            if t.running {
                Section("Running") {
                    let n = t.steps.count, i = min((t.state?.next ?? 0) + 1, n)
                    LabeledContent("Step \(i) of \(n)", value: t.current ?? "")
                    ProgressView(value: Double(i - 1), total: Double(max(n, 1)))
                    if let since = t.stepStarted {
                        TimelineView(.periodic(from: since, by: 1)) { ctx in
                            let s = ctx.date.timeIntervalSince(since)
                            LabeledContent("This step", value: SelfTestRunner.duration(s))
                            Text("A step stops by itself after its time limit (builds 20 min, installs 45 min). If one seems stuck, Skip This Step: the report then shows where every program was.")
                                .font(.footnote).foregroundStyle(.secondary)
                            // (not in a step's first seconds: a second tap would skip the next one)
                            Button("Skip This Step") { t.skipStep() }.disabled(s < 5)
                        }
                    }
                    Button("Stop Self-Test", role: .destructive) { t.stop() }
                }
            } else if t.unfinished {
                Section {
                    Label("Goes on after a relaunch through StikDebug (step \((t.state?.next ?? 0) + 1) of \(t.steps.count)).", systemImage: "arrow.clockwise.circle")
                    Button("Stop Self-Test", role: .destructive) { t.stop() }
                }
            } else {
                Section {
                    ForEach(app.languages.supported) { l in
                        Toggle(isOn: Binding(get: { chosen.contains(l.id) }, set: { on in if on { chosen.insert(l.id) } else { chosen.remove(l.id) } })) {
                            VStack(alignment: .leading) {
                                Text(l.name)
                                if let size = l.spec.size { Text(size).font(.caption).foregroundStyle(.secondary) }
                            }
                        }
                    }
                } header: { Text("Languages") } footer: { Text("Languages that are installed already are checked, not installed again.") }
                Section {
                    Button("Start Self-Test") { t.start(app.languages.supported.map(\.id).filter(chosen.contains)) }
                        .disabled(chosen.isEmpty || app.phase != .ready || !app.installing.isEmpty)
                } footer: {
                    if app.phase != .ready { Text("Debian has to be set up first.") }
                    else if !app.installing.isEmpty { Text("Wait for the install that is running.") }
                }
            }
            if let s = t.state, !s.results.isEmpty || !s.launches.isEmpty {
                Section("Results") {
                    ForEach(s.results) { r in
                        HStack(alignment: .firstTextBaseline) {
                            Image(systemName: ["ok": "checkmark.circle.fill", "FAIL": "xmark.octagon.fill", "skip": "minus.circle"][r.status] ?? "arrow.clockwise.circle")
                                .foregroundStyle(r.status == "ok" ? .green : (r.status == "FAIL" ? .red : (r.status == "skip" ? .secondary : .orange)))
                            VStack(alignment: .leading, spacing: 2) {
                                Text(r.name)
                                if !r.detail.isEmpty { Text(r.detail).font(.caption).foregroundStyle(.secondary) }
                            }
                        }
                    }
                    let ok = s.results.filter { $0.status == "ok" }.count, failed = s.results.filter { $0.status == "FAIL" }.count
                    let skipped = s.results.filter { $0.status == "skip" }.count
                    Text("\(ok) ok, \(failed) failed" + (skipped > 0 ? ", \(skipped) skipped" : "") + ", \(s.relaunches.count) relaunches"
                         + (s.finished != nil ? " · finished" : (s.stopped ? " · stopped" : "")))
                        .font(.callout.weight(.semibold))
                }
                Section {
                    ShareLink(item: t.reportURL) { Label("Share Report", systemImage: "square.and.arrow.up") }
                    LogShareLink()
                    if !t.running { Button("Discard Results", role: .destructive) { confirmDiscard = true } }
                } footer: { Text("The report has every step; for each failure and each step skipped by hand, its output and the end of the lxl log (with where every program was).") }
            }
        }
        .navigationTitle("Self-Test")
        .onAppear {
            if !t.running { t.writeReport() }   // (a report from an older build gets what this one adds)
            if chosen.isEmpty { chosen = Set(t.state?.languages ?? app.languages.supported.map(\.id)) }
            t.writeReport()
        }
        .confirmationDialog("Discard the self-test's results?", isPresented: $confirmDiscard, titleVisibility: .visible) {
            Button("Discard", role: .destructive) { t.discard() }
        }
    }
}
