import SwiftUI

struct SessionConfig: Identifiable {
    let id = UUID()
    let server: URL
    let hostId: String
    let password: String
}

/// Màn hình nhập ID / mật khẩu máy tính cần điều khiển.
struct ConnectView: View {
    @AppStorage("server") private var server = "ws://192.168.1.10:8080/ws"
    @AppStorage("hostId") private var hostId = ""
    @State private var password = ""
    @State private var status = ""
    @State private var active: SessionConfig?

    var body: some View {
        NavigationView {
            Form {
                Section(header: Text("Máy tính cần điều khiển")) {
                    TextField("ID máy tính", text: $hostId)
                        .keyboardType(.numberPad)
                    SecureField("Mật khẩu", text: $password)
                }
                Section(header: Text("Máy chủ"), footer: Text("Ví dụ: ws://192.168.1.10:8080/ws")) {
                    TextField("Signaling URL", text: $server)
                        .keyboardType(.URL)
                        .textInputAutocapitalization(.never)
                        .disableAutocorrection(true)
                }
                Section {
                    Button(action: connect) {
                        Text("Kết nối").frame(maxWidth: .infinity).font(.headline)
                    }
                    .disabled(hostId.isEmpty || password.isEmpty)
                    if !status.isEmpty {
                        Text(status).foregroundColor(.red).font(.footnote)
                    }
                }
            }
            .navigationTitle("RemoteDesk")
        }
        .navigationViewStyle(.stack)
        .fullScreenCover(item: $active) { cfg in
            SessionScreen(config: cfg) { reason in
                status = reason
                active = nil
            }
            .ignoresSafeArea()
        }
    }

    private func connect() {
        let trimmed = server.trimmingCharacters(in: .whitespacesAndNewlines)
        guard let url = URL(string: trimmed), url.scheme == "ws" || url.scheme == "wss" else {
            status = "Địa chỉ máy chủ không hợp lệ (phải bắt đầu bằng ws:// hoặc wss://)"
            return
        }
        status = ""
        active = SessionConfig(server: url, hostId: hostId.filter(\.isNumber), password: password)
    }
}

struct SessionScreen: UIViewControllerRepresentable {
    let config: SessionConfig
    let onEnd: (String) -> Void

    func makeUIViewController(context: Context) -> SessionViewController {
        SessionViewController(config: config, onEnd: onEnd)
    }

    func updateUIViewController(_ uiViewController: SessionViewController, context: Context) {}
}
