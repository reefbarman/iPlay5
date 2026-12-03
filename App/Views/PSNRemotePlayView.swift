import SwiftUI
import ChiakiKit

struct PSNRemotePlayView: View {
    @Environment(\.dismiss) private var dismiss

    let onPlay: (Console) -> Void

    @State private var devices: [PSNDevice] = []
    @State private var accountID = ""
    @State private var showingSignIn = false
    @State private var loading = false
    @State private var error: String?

    var body: some View {
        NavigationStack {
            List {
                Section("PlayStation Network") {
                    Button {
                        showingSignIn = true
                    } label: {
                        Label(
                            "Sign in to PSN",
                            systemImage: "person.crop.circle"
                        )
                    }
                    .disabled(loading)

                    Button {
                        Task { await refresh() }
                    } label: {
                        Label(
                            "Find PS5 consoles",
                            systemImage: "magnifyingglass"
                        )
                    }
                    .disabled(loading)

                    if loading {
                        HStack {
                            ProgressView()
                            Text("Connecting to PSN...")
                        }
                    }
                }

                if !devices.isEmpty {
                    Section("Your PlayStation consoles") {
                        ForEach(devices) { device in
                            Button {
                                play(device)
                            } label: {
                                HStack {
                                    Image(systemName: "playstation.logo")
                                        .font(.title2)

                                    VStack(alignment: .leading) {
                                        Text(device.name)
                                        Text(device.remotePlayEnabled
                                            ? "Remote Play enabled"
                                            : "Remote Play disabled")
                                            .font(.caption)
                                            .foregroundStyle(.secondary)
                                    }

                                    Spacer()

                                    Image(systemName: "play.circle.fill")
                                }
                            }
                            .disabled(!device.remotePlayEnabled || loading)
                        }
                    }
                }

                if let error {
                    Section {
                        Text(error)
                            .foregroundStyle(.red)
                    }
                }
            }
            .navigationTitle("PSN Remote Play")
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .cancellationAction) {
                    Button("Close") { dismiss() }
                }
            }
            .sheet(isPresented: $showingSignIn) {
                PSNSignInView { id in
                    accountID = id
                    devices = []
                }
            }
            .task {
                if (try? PSNAuth.storedCredentials()) != nil {
                    await refresh()
                }
            }
        }
    }

    @MainActor
    private func refresh() async {
        guard !loading else { return }

        loading = true
        error = nil
        devices = []

        defer { loading = false }

        do {
            let credentials = try await PSNAuth.validCredentials()

            accountID = credentials.accountID

            devices = try await PSNDiscovery.discover(
                token: credentials.accessToken,
                ps5: true
            )

            if devices.isEmpty {
                error = "No PS5 consoles found on this PSN account."
            }
        } catch {
            self.error = error.localizedDescription
        }
    }

    private func play(_ device: PSNDevice) {
        guard !accountID.isEmpty else { return }

        let console = Console(
            name: device.name,
            host: "",
            ps5: device.ps5,
            registKey: Data(),
            rpKey: Data(),
            mac: Data(),
            psnDeviceUID: device.uid,
            psnAccountID: accountID
        )

        onPlay(console)
    }
}
