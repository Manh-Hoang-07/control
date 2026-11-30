import Foundation
import SwiftUI

struct SessionConfig: Identifiable {
    let id = UUID()
    let server: URL
    let hostId: String
    let accountToken: String
}

private struct AccountResponse: Decodable {
    let token: String
    let account: AccountUser
}

private struct AccountUser: Decodable {
    let id: String
    let email: String
}

private struct AccountDevice: Decodable, Identifiable {
    let id: String
    let name: String
    let online: Bool
}

private struct DeviceListResponse: Decodable {
    let devices: [AccountDevice]
}

private struct PairCodeResponse: Decodable {
    let code: String
}

private struct APIErrorResponse: Decodable {
    let error: String
}

/// Đăng nhập tài khoản, ghép Host và chọn thiết bị để điều khiển.
struct ConnectView: View {
    @AppStorage("server") private var server = "wss://remote.monmon.io.vn/ws"
    @State private var email = ""
    @State private var password = ""
    @State private var token = ""
    @State private var accountEmail = ""
    @State private var devices: [AccountDevice] = []
    @State private var pairCommand = ""
    @State private var status = ""
    @State private var busy = false
    @State private var active: SessionConfig?

    var body: some View {
        NavigationView {
            Form {
                if token.isEmpty {
                    Section(header: Text("Tài khoản RemoteDesk")) {
                        TextField("Email", text: $email)
                            .keyboardType(.emailAddress)
                            .textInputAutocapitalization(.never)
                            .autocorrectionDisabled()
                        SecureField("Mật khẩu (ít nhất 12 ký tự)", text: $password)
                        HStack {
                            Button("Đăng nhập") {
                                Task { await authenticate(register: false) }
                            }
                            .disabled(busy)
                            Spacer()
                            Button("Tạo tài khoản") {
                                Task { await authenticate(register: true) }
                            }
                            .disabled(busy)
                        }
                    }
                } else {
                    Section(header: Text("Thiết bị của \(accountEmail)")) {
                        if devices.isEmpty {
                            Text("Chưa có thiết bị. Ghép Host Windows để bắt đầu.")
                                .foregroundColor(.secondary)
                        }
                        ForEach(devices) { device in
                            Button {
                                connect(device)
                            } label: {
                                HStack {
                                    VStack(alignment: .leading) {
                                        Text(device.name)
                                        Text(device.online ? "Đang trực tuyến" : "Ngoại tuyến")
                                            .font(.footnote)
                                            .foregroundColor(.secondary)
                                    }
                                    Spacer()
                                    if device.online {
                                        Image(systemName: "chevron.right")
                                            .foregroundColor(.secondary)
                                    }
                                }
                            }
                            .disabled(!device.online || busy)
                        }
                        Button("Làm mới danh sách") {
                            Task { await loadDevices() }
                        }
                        .disabled(busy)
                    }
                    Section(header: Text("Ghép máy Host mới")) {
                        Button("Tạo mã ghép máy") {
                            Task { await createPairCode() }
                        }
                        .disabled(busy)
                        if !pairCommand.isEmpty {
                            Text("Chạy lệnh này trên máy Windows (mã dùng một lần, hết hạn sau 10 phút):")
                                .font(.footnote)
                            Text(pairCommand)
                                .font(.system(.footnote, design: .monospaced))
                                .textSelection(.enabled)
                        }
                    }
                    Section {
                        Button("Đăng xuất", role: .destructive) {
                            Task { await logout() }
                        }
                    }
                }

                Section(header: Text("Máy chủ"), footer: Text("Dùng WSS/HTTPS khi kết nối qua Internet.")) {
                    TextField("Signaling URL", text: $server)
                        .keyboardType(.URL)
                        .textInputAutocapitalization(.never)
                        .autocorrectionDisabled()
                }
                if !status.isEmpty {
                    Section {
                        Text(status)
                            .foregroundColor(status.hasPrefix("Lỗi") ? .red : .secondary)
                            .font(.footnote)
                    }
                }
            }
            .navigationTitle("RemoteDesk")
        }
        .navigationViewStyle(.stack)
        .fullScreenCover(item: $active) { config in
            SessionScreen(config: config) { reason in
                status = reason
                active = nil
                Task { await loadDevices() }
            }
            .ignoresSafeArea()
        }
    }

    @MainActor
    private func authenticate(register: Bool) async {
        guard password.count >= 12 else {
            status = "Lỗi: Mật khẩu phải có ít nhất 12 ký tự."
            return
        }
        guard let url = apiURL(register ? "/api/auth/register" : "/api/auth/login") else {
            status = "Lỗi: Địa chỉ máy chủ không hợp lệ."
            return
        }
        busy = true
        defer { busy = false }
        status = register ? "Đang tạo tài khoản…" : "Đang đăng nhập…"
        do {
            var request = URLRequest(url: url)
            request.httpMethod = "POST"
            request.setValue("application/json", forHTTPHeaderField: "Content-Type")
            request.httpBody = try JSONSerialization.data(withJSONObject: [
                "email": email.trimmingCharacters(in: .whitespacesAndNewlines),
                "password": password
            ])
            let (data, response) = try await URLSession.shared.data(for: request)
            guard let http = response as? HTTPURLResponse else {
                throw APIClientError.invalidResponse
            }
            guard (200..<300).contains(http.statusCode) else {
                let apiError = try? JSONDecoder().decode(APIErrorResponse.self, from: data)
                throw APIClientError.server(serverErrorText(apiError?.error ?? "HTTP \(http.statusCode)"))
            }
            let result = try JSONDecoder().decode(AccountResponse.self, from: data)
            token = result.token
            accountEmail = result.account.email
            password = ""
            status = ""
            await loadDevices()
        } catch {
            status = "Lỗi: \(error.localizedDescription)"
        }
    }

    @MainActor
    private func loadDevices() async {
        guard !token.isEmpty, let url = apiURL("/api/devices") else { return }
        busy = true
        defer { busy = false }
        do {
            var request = URLRequest(url: url)
            request.setValue("Bearer \(token)", forHTTPHeaderField: "Authorization")
            let (data, response) = try await URLSession.shared.data(for: request)
            guard let http = response as? HTTPURLResponse else {
                throw APIClientError.invalidResponse
            }
            guard http.statusCode == 200 else {
                if http.statusCode == 401 {
                    token = ""
                    accountEmail = ""
                    devices = []
                }
                let apiError = try? JSONDecoder().decode(APIErrorResponse.self, from: data)
                throw APIClientError.server(serverErrorText(apiError?.error ?? "HTTP \(http.statusCode)"))
            }
            devices = try JSONDecoder().decode(DeviceListResponse.self, from: data).devices
            status = ""
        } catch {
            status = "Lỗi: \(error.localizedDescription)"
        }
    }

    @MainActor
    private func createPairCode() async {
        guard let url = apiURL("/api/devices/pair-code") else {
            status = "Lỗi: Địa chỉ máy chủ không hợp lệ."
            return
        }
        busy = true
        defer { busy = false }
        do {
            var request = URLRequest(url: url)
            request.httpMethod = "POST"
            request.setValue("Bearer \(token)", forHTTPHeaderField: "Authorization")
            let (data, response) = try await URLSession.shared.data(for: request)
            guard let http = response as? HTTPURLResponse else {
                throw APIClientError.invalidResponse
            }
            guard http.statusCode == 201 else {
                let apiError = try? JSONDecoder().decode(APIErrorResponse.self, from: data)
                if http.statusCode == 401 {
                    token = ""
                    accountEmail = ""
                    devices = []
                }
                throw APIClientError.server(serverErrorText(apiError?.error ?? "HTTP \(http.statusCode)"))
            }
            let result = try JSONDecoder().decode(PairCodeResponse.self, from: data)
            pairCommand = "remotedesk-host.exe --server \"\(server)\" --pair-code \(result.code)"
            status = ""
        } catch {
            status = "Lỗi: \(error.localizedDescription)"
        }
    }

    private func connect(_ device: AccountDevice) {
        guard let url = URL(string: server.trimmingCharacters(in: .whitespacesAndNewlines)),
              url.scheme == "ws" || url.scheme == "wss" else {
            status = "Lỗi: Signaling URL phải bắt đầu bằng ws:// hoặc wss://."
            return
        }
        active = SessionConfig(server: url, hostId: device.id, accountToken: token)
    }

    private func apiURL(_ path: String) -> URL? {
        guard var components = URLComponents(string: server.trimmingCharacters(in: .whitespacesAndNewlines)) else {
            return nil
        }
        switch components.scheme {
        case "wss": components.scheme = "https"
        case "ws": components.scheme = "http"
        default: return nil
        }
        components.path = path
        components.query = nil
        components.fragment = nil
        return components.url
    }

    private func serverErrorText(_ code: String) -> String {
        switch code {
        case "account-exists": return "Email này đã có tài khoản."
        case "invalid-credentials": return "Email hoặc mật khẩu không hợp lệ."
        case "unauthorized": return "Phiên đăng nhập hết hạn. Hãy đăng nhập lại."
        case "https-required": return "Đăng nhập cần kết nối HTTPS/WSS."
        case "rate-limited": return "Thử quá nhiều lần; vui lòng đợi rồi thử lại."
        case "pair-code-unavailable": return "Không tạo được mã ghép; hãy thử lại."
        default: return code
        }
    }

    @MainActor
    private func logout() async {
        let tokenToRevoke = token
        let url = apiURL("/api/auth/logout")
        token = ""
        accountEmail = ""
        devices = []
        pairCommand = ""
        password = ""
        status = ""
        guard let url, !tokenToRevoke.isEmpty else { return }
        do {
            var request = URLRequest(url: url)
            request.httpMethod = "POST"
            request.setValue("Bearer \(tokenToRevoke)", forHTTPHeaderField: "Authorization")
            let (_, response) = try await URLSession.shared.data(for: request)
            guard let http = response as? HTTPURLResponse, http.statusCode == 204 else {
                throw APIClientError.invalidResponse
            }
        } catch {
            status = "Lỗi: Đã đăng xuất trên thiết bị này nhưng chưa thu hồi được phiên máy chủ: \(error.localizedDescription)"
        }
    }
}

private enum APIClientError: LocalizedError {
    case invalidResponse
    case server(String)

    var errorDescription: String? {
        switch self {
        case .invalidResponse:
            return "Máy chủ trả về phản hồi không hợp lệ."
        case .server(let message):
            return message
        }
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
