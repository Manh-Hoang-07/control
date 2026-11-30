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
    @AppStorage("rememberedEmail") private var rememberedEmail = ""
    @State private var email = ""
    @State private var password = ""
    @State private var token = ""
    @State private var accountEmail = ""
    @State private var devices: [AccountDevice] = []
    @State private var pairCommand = ""
    @State private var status = ""
    @State private var busy = false
    @State private var restoringSession = true
    @State private var sessionRestoreStarted = false
    @State private var sessionActive = false

    var body: some View {
        NavigationView {
            Group {
                if !restoringSession && !token.isEmpty {
                    deviceHome
                } else {
                    loginForm
                }
            }
            .navigationTitle("RemoteDesk")
        }
        .navigationViewStyle(.stack)
        .task {
            await restoreSession()
        }
    }

    // MARK: - màn danh sách thiết bị (dọc, dạng thẻ)

    private var deviceHome: some View {
        ScrollView {
            VStack(spacing: 16) {
                if devices.isEmpty && !busy {
                    Text("Chưa có thiết bị. Ghép Host Windows để bắt đầu.")
                        .font(.subheadline)
                        .foregroundColor(.secondary)
                        .frame(maxWidth: .infinity, alignment: .leading)
                }
                ForEach(devices) { device in
                    DeviceCard(name: device.name, online: device.online) {
                        connect(device)
                    }
                    .disabled(!device.online || busy)
                }
                pairCard
                if !status.isEmpty {
                    Text(status)
                        .font(.footnote)
                        .foregroundColor(status.hasPrefix("Lỗi") ? .red : .secondary)
                        .frame(maxWidth: .infinity, alignment: .leading)
                }
            }
            .padding(16)
        }
        .refreshable { await loadDevices() }
        .toolbar {
            ToolbarItem(placement: .navigationBarLeading) {
                if busy { ProgressView() }
            }
            ToolbarItem(placement: .navigationBarTrailing) {
                Menu {
                    Text(accountEmail)
                    Button {
                        Task { await loadDevices() }
                    } label: {
                        Label("Làm mới danh sách", systemImage: "arrow.clockwise")
                    }
                    Button {
                        Task { await createPairCode() }
                    } label: {
                        Label("Ghép máy Host mới", systemImage: "plus")
                    }
                    Button(role: .destructive) {
                        Task { await logout() }
                    } label: {
                        Label("Đăng xuất", systemImage: "rectangle.portrait.and.arrow.right")
                    }
                } label: {
                    Image(systemName: "person.crop.circle")
                        .font(.title3)
                }
            }
        }
    }

    private var pairCard: some View {
        VStack(spacing: 10) {
            Button {
                Task { await createPairCode() }
            } label: {
                VStack(spacing: 8) {
                    Image(systemName: "plus")
                        .font(.system(size: 30, weight: .regular))
                    Text("Ghép máy Host mới")
                        .font(.subheadline)
                }
                .frame(maxWidth: .infinity, minHeight: 120)
            }
            .disabled(busy)
            if !pairCommand.isEmpty {
                VStack(alignment: .leading, spacing: 6) {
                    Text("Chạy lệnh này trên máy Windows (mã dùng một lần, hết hạn sau 10 phút):")
                        .font(.footnote)
                        .foregroundColor(.secondary)
                    Text(pairCommand)
                        .font(.system(.footnote, design: .monospaced))
                        .textSelection(.enabled)
                    Button {
                        UIPasteboard.general.string = pairCommand
                    } label: {
                        Label("Sao chép lệnh", systemImage: "doc.on.doc")
                            .font(.footnote)
                    }
                }
                .padding([.horizontal, .bottom], 14)
                .frame(maxWidth: .infinity, alignment: .leading)
            }
        }
        .background(RoundedRectangle(cornerRadius: 14).fill(Color(.secondarySystemBackground)))
    }

    // MARK: - màn đăng nhập

    private var loginForm: some View {
            Form {
                if restoringSession {
                    Section {
                        HStack {
                            ProgressView()
                            Text("Đang khôi phục phiên đăng nhập…")
                        }
                    }
                } else if token.isEmpty {
                    Section(header: Text("Tài khoản RemoteDesk")) {
                        TextField("Email", text: $email)
                            .keyboardType(.emailAddress)
                            .textInputAutocapitalization(.never)
                            .autocorrectionDisabled()
                        SecureField("Mật khẩu (ít nhất 12 ký tự)", text: $password)
                        Text("Phiên đăng nhập được lưu an toàn trên thiết bị. Chọn Đăng xuất để xóa.")
                            .font(.footnote)
                            .foregroundColor(.secondary)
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
    }

    @MainActor
    private func restoreSession() async {
        guard !sessionRestoreStarted else { return }
        sessionRestoreStarted = true
        defer { restoringSession = false }
        email = rememberedEmail

        do {
            guard let savedToken = try KeychainTokenStore.load() else { return }
            token = savedToken
            accountEmail = rememberedEmail
            await loadDevices()
        } catch {
            status = "Lỗi: Không thể khôi phục phiên đăng nhập: \(error.localizedDescription)"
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
            let normalizedEmail = email.trimmingCharacters(in: .whitespacesAndNewlines)
            request.httpBody = try JSONSerialization.data(withJSONObject: [
                "email": normalizedEmail,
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
            rememberedEmail = result.account.email
            email = result.account.email
            password = ""
            status = ""
            var tokenSaveError: Error?
            do {
                try KeychainTokenStore.save(result.token)
            } catch {
                tokenSaveError = error
            }
            await loadDevices()
            if token == result.token, let tokenSaveError {
                status = "Đã đăng nhập nhưng không thể lưu phiên trên thiết bị: \(tokenSaveError.localizedDescription)"
            }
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
                    expireSession()
                    return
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
                if http.statusCode == 401 {
                    expireSession()
                    return
                }
                let apiError = try? JSONDecoder().decode(APIErrorResponse.self, from: data)
                throw APIClientError.server(serverErrorText(apiError?.error ?? "HTTP \(http.statusCode)"))
            }
            let result = try JSONDecoder().decode(PairCodeResponse.self, from: data)
            pairCommand = "remotedesk-host.exe --server \"\(server)\" --pair-code \(result.code)"
            status = ""
        } catch {
            status = "Lỗi: \(error.localizedDescription)"
        }
    }

    @MainActor
    private func expireSession() {
        token = ""
        accountEmail = ""
        devices = []
        pairCommand = ""
        do {
            try KeychainTokenStore.delete()
            status = "Phiên đăng nhập hết hạn. Hãy đăng nhập lại."
        } catch {
            status = "Lỗi: Phiên đã hết hạn nhưng không xóa được token khỏi Keychain: \(error.localizedDescription)"
        }
    }

    private func connect(_ device: AccountDevice) {
        guard let url = URL(string: server.trimmingCharacters(in: .whitespacesAndNewlines)),
              url.scheme == "ws" || url.scheme == "wss" else {
            status = "Lỗi: Signaling URL phải bắt đầu bằng ws:// hoặc wss://."
            return
        }
        guard !sessionActive else { return }
        sessionActive = true
        status = ""
        SessionPresenter.present(SessionConfig(server: url, hostId: device.id, accountToken: token)) { reason in
            sessionActive = false
            status = reason
            Task { await loadDevices() }
        }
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
        email = rememberedEmail
        status = ""

        var warnings: [String] = []
        do {
            try KeychainTokenStore.delete()
        } catch {
            warnings.append("Không xóa được phiên đã lưu trên thiết bị: \(error.localizedDescription)")
        }

        if !tokenToRevoke.isEmpty {
            guard let url else {
                warnings.append("Không thu hồi được phiên trên máy chủ vì địa chỉ máy chủ không hợp lệ.")
                status = "Lỗi: " + warnings.joined(separator: " ")
                return
            }
            do {
                var request = URLRequest(url: url)
                request.httpMethod = "POST"
                request.setValue("Bearer \(tokenToRevoke)", forHTTPHeaderField: "Authorization")
                let (_, response) = try await URLSession.shared.data(for: request)
                guard let http = response as? HTTPURLResponse, http.statusCode == 204 else {
                    throw APIClientError.invalidResponse
                }
            } catch {
                warnings.append("Chưa thu hồi được phiên trên máy chủ: \(error.localizedDescription)")
            }
        }
        if !warnings.isEmpty { status = "Lỗi: " + warnings.joined(separator: " ") }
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

/// Thẻ thiết bị: khung 16:9 kiểu màn hình máy tính, nhãn Windows, tên và trạng thái.
private struct DeviceCard: View {
    let name: String
    let online: Bool
    let action: () -> Void

    var body: some View {
        Button(action: action) {
            ZStack {
                LinearGradient(colors: online
                               ? [Color(red: 0.10, green: 0.32, blue: 0.62), Color(red: 0.05, green: 0.14, blue: 0.30)]
                               : [Color(white: 0.22), Color(white: 0.12)],
                               startPoint: .topLeading, endPoint: .bottomTrailing)
                Image(systemName: "desktopcomputer")
                    .font(.system(size: 54, weight: .thin))
                    .foregroundColor(.white.opacity(online ? 0.85 : 0.4))
                VStack {
                    HStack {
                        Spacer()
                        Label("Windows", systemImage: "pc")
                            .font(.caption2.weight(.semibold))
                            .padding(.horizontal, 8)
                            .padding(.vertical, 4)
                            .background(Capsule().fill(Color.blue))
                            .foregroundColor(.white)
                    }
                    Spacer()
                    HStack(spacing: 6) {
                        Circle()
                            .fill(online ? Color.green : Color.gray)
                            .frame(width: 8, height: 8)
                        Text(name)
                            .font(.subheadline.weight(.semibold))
                            .lineLimit(1)
                        Text(online ? "· Trực tuyến" : "· Ngoại tuyến")
                            .font(.caption)
                            .opacity(0.8)
                        Spacer()
                    }
                    .foregroundColor(.white)
                    .padding(.horizontal, 10)
                    .padding(.vertical, 6)
                    .background(Capsule().fill(Color.black.opacity(0.45)))
                }
                .padding(10)
            }
            .aspectRatio(16 / 9, contentMode: .fit)
            .clipShape(RoundedRectangle(cornerRadius: 14))
            .overlay(RoundedRectangle(cornerRadius: 14)
                .stroke(online ? Color.blue : Color.clear, lineWidth: 2))
        }
        .buttonStyle(.plain)
    }
}
