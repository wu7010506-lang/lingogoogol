export module storage.google.cloud;
import std;
import storage.google.oauth;
import storage.state;

export {
    struct cloud_project_t { std::string id, name; };
    struct cloud_service_account_t { std::string address, path; };
    auto google_cloud_projects(const std::shared_ptr<google_oauth_user_t>& user,
        const std::shared_ptr<request_control_t>& control) -> std::vector<cloud_project_t>;
    auto google_cloud_create_project(const std::shared_ptr<google_oauth_user_t>& user,
        const std::shared_ptr<request_control_t>& control, const std::string& name) -> std::string;
    auto google_cloud_accounts(const std::shared_ptr<google_oauth_user_t>& user,
        const std::shared_ptr<request_control_t>& control, const std::string& project)
        -> std::vector<cloud_service_account_t>;
    // Preparing the project precedes the name dialog; creating the account/key
    // is a separate step so dismissing that dialog never creates a private key.
    auto google_cloud_prepare(const std::shared_ptr<google_oauth_user_t>& user,
                              const std::shared_ptr<request_control_t>& control) -> std::string;
    auto google_cloud_validate_account(const std::string& name) -> void;
    auto google_cloud_create_account(const std::shared_ptr<google_oauth_user_t>& user,
                                    const std::shared_ptr<request_control_t>& control,
                                    const std::string& project, const std::string& name,
                                    const std::filesystem::path& directory = "key") -> std::filesystem::path;
    using cloud_transport_fn = std::function<oauth_response_t(
        const std::string& method, const std::string& url, const std::string& body,
        const std::shared_ptr<request_control_t>& control)>;
    using cloud_probe_fn = std::function<void(
        const std::filesystem::path& key_path,
        const std::shared_ptr<request_control_t>& control,
        std::chrono::seconds timeout)>;

    auto google_cloud_probe_account(
        const std::filesystem::path& key_path,
        const std::shared_ptr<request_control_t>& control,
        std::chrono::seconds timeout = std::chrono::seconds{ 90 }) -> void;

    auto google_cloud_provision_with_transport(
        const std::shared_ptr<google_oauth_user_t>& user,
        const std::shared_ptr<request_control_t>& control, const std::string& setup_id,
        const std::vector<std::size_t>& account_counts, std::atomic_size_t& completed,
        const cloud_transport_fn& transport = {},
        const cloud_probe_fn& probe = {}) -> std::vector<std::string>;

    auto google_cloud_provision(const std::shared_ptr<google_oauth_user_t>& user,
        const std::shared_ptr<request_control_t>& control, const std::string& setup_id,
        const std::vector<std::size_t>& account_counts, std::atomic_size_t& completed)
        -> std::vector<std::string>;
}
