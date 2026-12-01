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

/// Đăng nhập tài khoản, quản lý thiết bị và điều khiển máy tính Windows.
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
    @State private var refreshing = false
    @State private var restoringSession = true
    @State private var sessionRestoreStarted = false
    @State private var sessionActive = false
    @State private var showServerConfig = false

    // Alert thông báo lỗi rõ ràng
    @State private var showAlert = false
    @State private var alertTitle = "Thông báo"
    @State private var alertMessage = ""

    // Đổi mật khẩu
    @State private var showChangePassword = false

    // Đổi tên / xóa thiết bị
    @State private var renamingDevice: AccountDevice?
    @State private var renameText = ""
    @State private var showRenameSheet = false
    @State private var deletingDevice: AccountDevice?
    @State private var showDeleteConfirm = false

    private let bgColor = Color(red: 0.04, green: 0.06, blue: 0.10)
    private let cardBg = Color(red: 0.09, green: 0.12, blue: 0.18)

    var body: some View {
        NavigationView {
            ZStack {
                bgColor.ignoresSafeArea()
                if !restoringSession && !token.isEmpty {
                    deviceHome
                } else {
                    loginView
                }
            }
            .navigationTitle(token.isEmpty ? "" : "RemoteDesk")
            .navigationBarTitleDisplayMode(.inline)
        }
        .navigationViewStyle(.stack)
        .task {
            await restoreSession()
        }
        .alert(alertTitle, isPresented: $showAlert) {
            Button("Đóng", role: .cancel) {}
        } message: {
            Text(alertMessage)
        }
        .alert("Gỡ thiết bị khỏi tài khoản?", isPresented: $showDeleteConfirm, presenting: deletingDevice) { device in
            Button("Gỡ thiết bị", role: .destructive) {
                Task { await deleteDevice(device) }
            }
            Button("Hủy", role: .cancel) {}
        } message: { device in
            Text("Máy tính \"\(device.name)\" (ID \(device.id)) sẽ bị gỡ khỏi danh sách.")
        }
        .sheet(isPresented: $showChangePassword) {
            ChangePasswordSheet(
                onSubmit: { currentPw, newPw in
                    await changePassword(current: currentPw, next: newPw)
                }
            )
        }
        .sheet(isPresented: $showRenameSheet) {
            RenameDeviceSheet(
                name: $renameText,
                onSave: {
                    guard let dev = renamingDevice else {
                        return "Không tìm thấy thiết bị cần đổi tên."
                    }
                    return await renameDevice(dev, to: renameText)
                }
            )
        }
    }

    // MARK: - Màn danh sách thiết bị

    private var deviceHome: some View {
        ScrollView {
            VStack(spacing: 16) {
                accountSummaryBanner

                if devices.isEmpty && !refreshing {
                    emptyDevicesCard
                } else {
                    LazyVStack(spacing: 14) {
                        ForEach(devices) { device in
                            DeviceCard(
                                device: device,
                                disabled: !device.online || sessionActive,
                                onConnect: { connect(device) },
                                onRename: {
                                    renamingDevice = device
                                    renameText = device.name
                                    showRenameSheet = true
                                },
                                onDelete: {
                                    deletingDevice = device
                                    showDeleteConfirm = true
                                }
                            )
                        }
                    }
                }

                if !pairCommand.isEmpty {
                    pairCommandCard
                }

                if !status.isEmpty {
                    HStack(spacing: 8) {
                        Image(systemName: status.hasPrefix("Lỗi") ? "exclamationmark.triangle.fill" : "info.circle.fill")
                            .foregroundColor(status.hasPrefix("Lỗi") ? .red : .blue)
                        Text(status)
                            .font(.footnote)
                            .foregroundColor(status.hasPrefix("Lỗi") ? .red : .secondary)
                        Spacer()
                    }
                    .padding(12)
                    .background(RoundedRectangle(cornerRadius: 12).fill(cardBg))
                }
            }
            .padding(16)
        }
        .refreshable { await loadDevices(clearStatus: true) }
        .toolbar {
            ToolbarItem(placement: .navigationBarLeading) {
                if refreshing || busy {
                    ProgressView().tint(.white)
                }
            }
            ToolbarItem(placement: .navigationBarTrailing) {
                Menu {
                    if !accountEmail.isEmpty {
                        Text(accountEmail)
                    }
                    Button {
                        Task { await loadDevices(clearStatus: true) }
                    } label: {
                        Label("Làm mới danh sách", systemImage: "arrow.clockwise")
                    }
                    Button {
                        showChangePassword = true
                    } label: {
                        Label("Đổi mật khẩu", systemImage: "key.fill")
                    }
                    Button {
                        Task { await createPairCode() }
                    } label: {
                        Label("Ghép bằng mã 8 số", systemImage: "number.square")
                    }
                    Divider()
                    Button(role: .destructive) {
                        Task { await logout() }
                    } label: {
                        Label("Đăng xuất", systemImage: "rectangle.portrait.and.arrow.right")
                    }
                } label: {
                    Image(systemName: "person.crop.circle.fill")
                        .font(.title3)
                        .foregroundColor(.blue)
                }
            }
        }
    }

    private var accountSummaryBanner: some View {
        let onlineCount = devices.filter(\.online).count
        return HStack(spacing: 12) {
            ZStack {
                Circle()
                    .fill(LinearGradient(colors: [.blue, Color(red: 0.35, green: 0.35, blue: 0.95)],
                                         startPoint: .topLeading, endPoint: .bottomTrailing))
                    .frame(width: 42, height: 42)
                Image(systemName: "display.2")
                    .font(.system(size: 18, weight: .semibold))
                    .foregroundColor(.white)
            }
            VStack(alignment: .leading, spacing: 2) {
                Text(accountEmail.isEmpty ? "Tài khoản RemoteDesk" : accountEmail)
                    .font(.subheadline.weight(.semibold))
                    .foregroundColor(.white)
                    .lineLimit(1)
                Text("\(onlineCount) trực tuyến · \(devices.count) thiết bị")
                    .font(.caption)
                    .foregroundColor(.secondary)
            }
            Spacer()
            Button {
                Task { await loadDevices(clearStatus: true) }
            } label: {
                Image(systemName: "arrow.clockwise")
                    .font(.subheadline.weight(.semibold))
                    .foregroundColor(.white.opacity(0.85))
                    .frame(width: 44, height: 44)
                    .background(Circle().fill(Color.white.opacity(0.08)))
                    .contentShape(Circle())
            }
            .accessibilityLabel("Làm mới danh sách")
            .disabled(refreshing)
        }
        .padding(14)
        .background(
            RoundedRectangle(cornerRadius: 16)
                .fill(cardBg)
                .overlay(RoundedRectangle(cornerRadius: 16).stroke(Color.white.opacity(0.08), lineWidth: 1))
        )
    }

    private var emptyDevicesCard: some View {
        VStack(spacing: 14) {
            Image(systemName: "desktopcomputer")
                .font(.system(size: 42, weight: .light))
                .foregroundColor(.blue.opacity(0.85))
            Text("Chưa có máy tính nào")
                .font(.headline)
                .foregroundColor(.white)
            Text("Trên máy tính Windows đã cài RemoteDesk Host, mở \"Liên kết tài khoản RemoteDesk\" trong Start Menu và đăng nhập bằng email này.")
                .font(.footnote)
                .foregroundColor(.secondary)
                .multilineTextAlignment(.center)
            Button {
                Task { await createPairCode() }
            } label: {
                Label("Hoặc tạo mã ghép 8 số", systemImage: "number.square")
                    .font(.subheadline.weight(.medium))
                    .padding(.horizontal, 16)
                    .padding(.vertical, 10)
                    .background(Capsule().fill(Color.blue.opacity(0.18)))
                    .foregroundColor(.blue)
            }
            .disabled(busy)
        }
        .padding(24)
        .frame(maxWidth: .infinity)
        .background(
            RoundedRectangle(cornerRadius: 16)
                .fill(cardBg)
                .overlay(RoundedRectangle(cornerRadius: 16).stroke(Color.white.opacity(0.08), lineWidth: 1))
        )
    }

    private var pairCommandCard: some View {
        VStack(alignment: .leading, spacing: 10) {
            HStack {
                Label("Mã ghép máy tạm thời (10 phút)", systemImage: "number.square.fill")
                    .font(.subheadline.weight(.semibold))
                    .foregroundColor(.white)
                Spacer()
                Button {
                    pairCommand = ""
                } label: {
                    Image(systemName: "xmark.circle.fill")
                        .foregroundColor(.secondary)
                        .frame(width: 44, height: 44)
                        .contentShape(Rectangle())
                }
                .accessibilityLabel("Đóng mã ghép")
            }
            Text(pairCommand)
                .font(.system(.caption, design: .monospaced))
                .foregroundColor(.white.opacity(0.9))
                .padding(10)
                .frame(maxWidth: .infinity, alignment: .leading)
                .background(RoundedRectangle(cornerRadius: 8).fill(Color.black.opacity(0.35)))
                .textSelection(.enabled)
            Button {
                UIPasteboard.general.string = pairCommand
                status = "Đã sao chép lệnh ghép máy."
            } label: {
                Label("Sao chép lệnh", systemImage: "doc.on.doc")
                    .font(.footnote.weight(.medium))
            }
        }
        .padding(14)
        .background(
            RoundedRectangle(cornerRadius: 14)
                .fill(cardBg)
                .overlay(RoundedRectangle(cornerRadius: 14).stroke(Color.blue.opacity(0.35), lineWidth: 1))
        )
    }

    // MARK: - Màn đăng nhập

    private var loginView: some View {
        ScrollView {
            VStack(spacing: 24) {
                VStack(spacing: 10) {
                    ZStack {
                        RoundedRectangle(cornerRadius: 22)
                            .fill(LinearGradient(colors: [Color(red: 0.18, green: 0.48, blue: 0.98), Color(red: 0.36, green: 0.25, blue: 0.92)],
                                                 startPoint: .topLeading, endPoint: .bottomTrailing))
                            .frame(width: 72, height: 72)
                            .shadow(color: Color.blue.opacity(0.35), radius: 16, y: 6)
                        Image(systemName: "display.2")
                            .font(.system(size: 32, weight: .semibold))
                            .foregroundColor(.white)
                    }
                    Text("RemoteDesk")
                        .font(.system(size: 28, weight: .bold))
                        .foregroundColor(.white)
                    Text("Điều khiển máy tính Windows mượt mà từ iPhone")
                        .font(.subheadline)
                        .foregroundColor(.secondary)
                        .multilineTextAlignment(.center)
                }
                .padding(.top, 28)

                if restoringSession {
                    VStack(spacing: 12) {
                        ProgressView().tint(.white)
                        Text("Đang khôi phục phiên đăng nhập…")
                            .font(.subheadline)
                            .foregroundColor(.secondary)
                    }
                    .padding(28)
                    .frame(maxWidth: .infinity)
                    .background(RoundedRectangle(cornerRadius: 18).fill(cardBg))
                } else {
                    VStack(spacing: 14) {
                        HStack(spacing: 10) {
                            Image(systemName: "envelope.fill")
                                .foregroundColor(.secondary)
                                .frame(width: 20)
                            TextField("Email", text: $email)
                                .keyboardType(.emailAddress)
                                .textInputAutocapitalization(.never)
                                .autocorrectionDisabled()
                        }
                        .padding(14)
                        .background(RoundedRectangle(cornerRadius: 12).fill(Color.black.opacity(0.28)))
                        .overlay(RoundedRectangle(cornerRadius: 12).stroke(Color.white.opacity(0.08), lineWidth: 1))

                        HStack(spacing: 10) {
                            Image(systemName: "lock.fill")
                                .foregroundColor(.secondary)
                                .frame(width: 20)
                            SecureField("Mật khẩu (tối thiểu 12 ký tự)", text: $password)
                        }
                        .padding(14)
                        .background(RoundedRectangle(cornerRadius: 12).fill(Color.black.opacity(0.28)))
                        .overlay(RoundedRectangle(cornerRadius: 12).stroke(Color.white.opacity(0.08), lineWidth: 1))

                        Button {
                            Task { await authenticate(register: false) }
                        } label: {
                            HStack {
                                if busy { ProgressView().tint(.white) }
                                Text("Đăng nhập")
                                    .font(.headline)
                            }
                            .frame(maxWidth: .infinity)
                            .padding(.vertical, 14)
                            .background(LinearGradient(colors: [Color.blue, Color(red: 0.25, green: 0.42, blue: 0.96)],
                                                         startPoint: .leading, endPoint: .trailing))
                            .foregroundColor(.white)
                            .cornerRadius(12)
                        }
                        .disabled(busy)

                        Button {
                            Task { await authenticate(register: true) }
                        } label: {
                            Text("Tạo tài khoản mới")
                                .font(.subheadline.weight(.semibold))
                                .frame(maxWidth: .infinity)
                                .padding(.vertical, 12)
                                .background(RoundedRectangle(cornerRadius: 12).fill(Color.white.opacity(0.07)))
                                .foregroundColor(.white)
                        }
                        .disabled(busy)

                        DisclosureGroup("Cấu hình máy chủ", isExpanded: $showServerConfig) {
                            VStack(alignment: .leading, spacing: 6) {
                                TextField("wss://...", text: $server)
                                    .keyboardType(.URL)
                                    .textInputAutocapitalization(.never)
                                    .autocorrectionDisabled()
                                    .font(.footnote.monospaced())
                                    .padding(10)
                                    .background(RoundedRectangle(cornerRadius: 8).fill(Color.black.opacity(0.3)))
                                Text("Dùng WSS/HTTPS khi kết nối qua Internet.")
                                    .font(.caption2)
                                    .foregroundColor(.secondary)
                            }
                            .padding(.top, 8)
                        }
                        .font(.footnote)
                        .foregroundColor(.secondary)
                        .padding(.top, 4)
                    }
                    .padding(18)
                    .background(
                        RoundedRectangle(cornerRadius: 18)
                            .fill(cardBg)
                            .overlay(RoundedRectangle(cornerRadius: 18).stroke(Color.white.opacity(0.08), lineWidth: 1))
                    )
                }

                if !status.isEmpty {
                    Text(status)
                        .font(.footnote)
                        .foregroundColor(status.hasPrefix("Lỗi") ? .red : .secondary)
                        .multilineTextAlignment(.center)
                }
            }
            .padding(20)
        }
    }

    // MARK: - API & Session Actions

    @MainActor
    private func showErrorAlert(_ title: String, _ message: String) {
        alertTitle = title
        alertMessage = message
        showAlert = true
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
            await loadDevices(clearStatus: true)
        } catch {
            status = "Lỗi: Không thể khôi phục phiên đăng nhập: \(error.localizedDescription)"
        }
    }

    @MainActor
    private func authenticate(register: Bool) async {
        guard password.count >= 12 else {
            showErrorAlert("Mật khẩu quá ngắn", "Mật khẩu phải có ít nhất 12 ký tự.")
            return
        }
        guard let url = apiURL(register ? "/api/auth/register" : "/api/auth/login") else {
            showErrorAlert("Lỗi cấu hình", "Địa chỉ máy chủ không hợp lệ.")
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
            do {
                try KeychainTokenStore.save(result.token)
            } catch {
                status = "Đã đăng nhập nhưng không lưu được phiên: \(error.localizedDescription)"
            }
            await loadDevices(clearStatus: false)
        } catch {
            status = ""
            showErrorAlert(register ? "Không tạo được tài khoản" : "Đăng nhập thất bại", error.localizedDescription)
        }
    }

    @MainActor
    private func loadDevices(clearStatus: Bool) async {
        guard !token.isEmpty, let url = apiURL("/api/devices") else { return }
        refreshing = true
        defer { refreshing = false }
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
                .sorted { ($0.online ? 0 : 1, $0.name.lowercased()) < ($1.online ? 0 : 1, $1.name.lowercased()) }
            if clearStatus { status = "" }
        } catch {
            status = "Lỗi: \(error.localizedDescription)"
        }
    }

    @MainActor
    private func changePassword(current: String, next: String) async -> String? {
        guard next.count >= 12 else { return "Mật khẩu mới phải có ít nhất 12 ký tự." }
        guard let url = apiURL("/api/auth/change-password") else { return "Địa chỉ máy chủ không hợp lệ." }
        do {
            var request = URLRequest(url: url)
            request.httpMethod = "POST"
            request.setValue("Bearer \(token)", forHTTPHeaderField: "Authorization")
            request.setValue("application/json", forHTTPHeaderField: "Content-Type")
            request.httpBody = try JSONSerialization.data(withJSONObject: [
                "currentPassword": current,
                "newPassword": next
            ])
            let (data, response) = try await URLSession.shared.data(for: request)
            guard let http = response as? HTTPURLResponse else { return "Phản hồi không hợp lệ." }
            if http.statusCode == 204 {
                status = "Đã đổi mật khẩu thành công."
                return nil
            }
            if http.statusCode == 401 {
                let apiError = try? JSONDecoder().decode(APIErrorResponse.self, from: data)
                if apiError?.error == "invalid-credentials" {
                    return "Mật khẩu hiện tại không đúng."
                }
                expireSession()
                return "Phiên đăng nhập hết hạn."
            }
            let apiError = try? JSONDecoder().decode(APIErrorResponse.self, from: data)
            return serverErrorText(apiError?.error ?? "HTTP \(http.statusCode)")
        } catch {
            return error.localizedDescription
        }
    }

    @MainActor
    private func renameDevice(_ device: AccountDevice, to newName: String) async -> String? {
        let trimmed = newName.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !trimmed.isEmpty else { return "Tên thiết bị không được để trống." }
        guard let url = apiURL("/api/devices/\(device.id)") else { return "Địa chỉ máy chủ không hợp lệ." }
        do {
            var request = URLRequest(url: url)
            request.httpMethod = "PATCH"
            request.setValue("Bearer \(token)", forHTTPHeaderField: "Authorization")
            request.setValue("application/json", forHTTPHeaderField: "Content-Type")
            request.httpBody = try JSONSerialization.data(withJSONObject: ["name": trimmed])
            let (data, response) = try await URLSession.shared.data(for: request)
            guard let http = response as? HTTPURLResponse else { return "Phản hồi không hợp lệ." }
            if http.statusCode == 200 {
                await loadDevices(clearStatus: true)
                return nil
            }
            let apiError = try? JSONDecoder().decode(APIErrorResponse.self, from: data)
            return serverErrorText(apiError?.error ?? "HTTP \(http.statusCode)")
        } catch {
            return error.localizedDescription
        }
    }

    @MainActor
    private func deleteDevice(_ device: AccountDevice) async {
        guard let url = apiURL("/api/devices/\(device.id)") else { return }
        busy = true
        defer { busy = false }
        do {
            var request = URLRequest(url: url)
            request.httpMethod = "DELETE"
            request.setValue("Bearer \(token)", forHTTPHeaderField: "Authorization")
            let (data, response) = try await URLSession.shared.data(for: request)
            guard let http = response as? HTTPURLResponse else { throw APIClientError.invalidResponse }
            if http.statusCode == 204 {
                await loadDevices(clearStatus: true)
                return
            }
            let apiError = try? JSONDecoder().decode(APIErrorResponse.self, from: data)
            throw APIClientError.server(serverErrorText(apiError?.error ?? "HTTP \(http.statusCode)"))
        } catch {
            showErrorAlert("Không gỡ được thiết bị", error.localizedDescription)
        }
    }

    @MainActor
    private func createPairCode() async {
        guard let url = apiURL("/api/devices/pair-code") else {
            showErrorAlert("Lỗi cấu hình", "Địa chỉ máy chủ không hợp lệ.")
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
            showErrorAlert("Không tạo được mã ghép", error.localizedDescription)
        }
    }

    @MainActor
    private func expireSession() {
        token = ""
        accountEmail = ""
        devices = []
        pairCommand = ""
        try? KeychainTokenStore.delete()
        showErrorAlert("Phiên đăng nhập hết hạn", "Vui lòng đăng nhập lại.")
    }

    private func connect(_ device: AccountDevice) {
        guard let url = URL(string: server.trimmingCharacters(in: .whitespacesAndNewlines)),
              url.scheme == "ws" || url.scheme == "wss" else {
            showErrorAlert("Lỗi cấu hình", "Signaling URL phải bắt đầu bằng ws:// hoặc wss://.")
            return
        }
        guard !sessionActive else { return }
        sessionActive = true
        status = ""
        SessionPresenter.present(SessionConfig(server: url, hostId: device.id, accountToken: token)) { reason in
            sessionActive = false
            if !reason.isEmpty && reason != "Đã ngắt kết nối" {
                status = "Lỗi: \(reason)"
                showErrorAlert("Không thể kết nối tới \(device.name)", reason)
            } else {
                status = ""
            }
            Task { await loadDevices(clearStatus: false) }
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
        case "invalid-new-password": return "Mật khẩu mới phải có ít nhất 12 ký tự."
        case "invalid-name": return "Tên thiết bị không hợp lệ."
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

        try? KeychainTokenStore.delete()
        if !tokenToRevoke.isEmpty, let url {
            var request = URLRequest(url: url)
            request.httpMethod = "POST"
            request.setValue("Bearer \(tokenToRevoke)", forHTTPHeaderField: "Authorization")
            _ = try? await URLSession.shared.data(for: request)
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

// MARK: - Sheets

private struct ChangePasswordSheet: View {
    @Environment(\.dismiss) private var dismiss
    @State private var currentPassword = ""
    @State private var newPassword = ""
    @State private var confirmPassword = ""
    @State private var errorText = ""
    @State private var saving = false

    let onSubmit: (String, String) async -> String?

    var body: some View {
        NavigationView {
            Form {
                Section(header: Text("Mật khẩu hiện tại")) {
                    SecureField("Nhập mật khẩu hiện tại", text: $currentPassword)
                }
                Section(header: Text("Mật khẩu mới (ít nhất 12 ký tự)")) {
                    SecureField("Mật khẩu mới", text: $newPassword)
                    SecureField("Nhập lại mật khẩu mới", text: $confirmPassword)
                }
                if !errorText.isEmpty {
                    Section {
                        Text(errorText).foregroundColor(.red).font(.footnote)
                    }
                }
            }
            .navigationTitle("Đổi mật khẩu")
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .cancellationAction) {
                    Button("Hủy") { dismiss() }
                }
                ToolbarItem(placement: .confirmationAction) {
                    Button("Lưu") {
                        Task { await save() }
                    }
                    .disabled(saving)
                }
            }
        }
    }

    @MainActor
    private func save() async {
        guard newPassword == confirmPassword else {
            errorText = "Mật khẩu nhập lại không khớp."
            return
        }
        saving = true
        defer { saving = false }
        if let err = await onSubmit(currentPassword, newPassword) {
            errorText = err
        } else {
            dismiss()
        }
    }
}

private struct RenameDeviceSheet: View {
    @Environment(\.dismiss) private var dismiss
    @Binding var name: String
    @State private var errorText = ""
    @State private var saving = false

    let onSave: () async -> String?

    var body: some View {
        NavigationView {
            Form {
                Section(header: Text("Tên hiển thị máy tính")) {
                    TextField("Ví dụ: Laptop ở nhà", text: $name)
                }
                if !errorText.isEmpty {
                    Section {
                        Text(errorText).foregroundColor(.red).font(.footnote)
                    }
                }
            }
            .navigationTitle("Đổi tên thiết bị")
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .cancellationAction) {
                    Button("Hủy") { dismiss() }
                }
                ToolbarItem(placement: .confirmationAction) {
                    Button("Lưu") {
                        Task {
                            saving = true
                            defer { saving = false }
                            if let err = await onSave() {
                                errorText = err
                            } else {
                                dismiss()
                            }
                        }
                    }
                    .disabled(saving)
                }
            }
        }
    }
}

// MARK: - Thẻ thiết bị

private struct DeviceCard: View {
    let device: AccountDevice
    let disabled: Bool
    let onConnect: () -> Void
    let onRename: () -> Void
    let onDelete: () -> Void

    var body: some View {
        ZStack(alignment: .topTrailing) {
            Button(action: onConnect) {
                VStack(alignment: .leading, spacing: 14) {
                    HStack(spacing: 12) {
                        ZStack {
                            RoundedRectangle(cornerRadius: 12)
                                .fill(device.online ? Color.blue.opacity(0.24) : Color.white.opacity(0.06))
                                .frame(width: 46, height: 46)
                            Image(systemName: "desktopcomputer")
                                .font(.system(size: 22, weight: .medium))
                                .foregroundColor(device.online ? .blue : .gray)
                        }
                        VStack(alignment: .leading, spacing: 3) {
                            Text(device.name)
                                .font(.headline)
                                .foregroundColor(.white)
                                .lineLimit(1)
                            Text("ID \(device.id)")
                                .font(.caption.monospaced())
                                .foregroundColor(.secondary)
                        }
                        Spacer(minLength: 32)
                    }

                    HStack {
                        HStack(spacing: 6) {
                            Circle()
                                .fill(device.online ? Color.green : Color.gray)
                                .frame(width: 8, height: 8)
                            Text(device.online ? "Đang trực tuyến" : "Ngoại tuyến")
                                .font(.caption.weight(.medium))
                                .foregroundColor(device.online ? .green : .secondary)
                        }
                        Spacer()
                        if device.online {
                            Text("Chạm để điều khiển")
                                .font(.caption.weight(.semibold))
                                .foregroundColor(.blue)
                        }
                    }
                }
                .padding(16)
                .background(
                    RoundedRectangle(cornerRadius: 16)
                        .fill(
                            LinearGradient(
                                colors: device.online
                                    ? [Color(red: 0.10, green: 0.18, blue: 0.32), Color(red: 0.08, green: 0.11, blue: 0.18)]
                                    : [Color(red: 0.09, green: 0.11, blue: 0.15), Color(red: 0.08, green: 0.09, blue: 0.13)],
                                startPoint: .topLeading,
                                endPoint: .bottomTrailing
                            )
                        )
                        .overlay(
                            RoundedRectangle(cornerRadius: 16)
                                .stroke(device.online ? Color.blue.opacity(0.45) : Color.white.opacity(0.06), lineWidth: 1)
                        )
                )
            }
            .buttonStyle(.plain)
            .disabled(disabled)

            Menu {
                Button(action: onRename) {
                    Label("Đổi tên máy", systemImage: "pencil")
                }
                Button(role: .destructive, action: onDelete) {
                    Label("Gỡ khỏi tài khoản", systemImage: "trash")
                }
            } label: {
                Image(systemName: "ellipsis")
                    .font(.subheadline.weight(.semibold))
                    .foregroundColor(.secondary)
                    .padding(10)
                    .contentShape(Rectangle())
            }
            .padding(6)
        }
    }
}
