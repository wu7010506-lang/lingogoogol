module;

#include <nlohmann/json.hpp>

module storage.google.drive.blob;

import std;

import storage.http;
import storage.google.batch;
import storage.google.account;

namespace
{
    auto upload_metadata(const google_easy_t& easy, const std::string& name,
                         const std::string& content) -> nlohmann::json
    {
        auto account = easy.m_account_context ? std::static_pointer_cast<google_account_t>(easy.m_account_context) :
                                               google_account_t::default_shared();
        auto data = nlohmann::json{{"name",name},{"description",content}};
        // Each metadata blob, including the logical root and reserve blobs,
        // must be created in the hidden space when using drive.appdata.
        if (account->appdata()) data["parents"] = {"appDataFolder"};
        return data;
    }

    auto account_space(const google_easy_t& easy) -> std::string
    {
        auto account = easy.m_account_context ? std::static_pointer_cast<google_account_t>(easy.m_account_context) :
                                               google_account_t::default_shared();
        return account->appdata() ? "appDataFolder" : "drive";
    }

    auto create_verify(std::string_view id, std::string space, const std::string& name_str,
                       const std::string& content_str, bool durable_reservation) -> blob_create_verify_t
    {
        if (id.empty() || id == "null")
            throw std::invalid_argument{ "Missing pre-generated blob ID." };
        const auto name_sha = storage_digest(name_str);
        const auto desc_sha = storage_digest(content_str);
        const auto op_nonce = storage_digest(std::string{id} + "|" + name_sha + "|" + desc_sha).substr(0, 32);
        return { std::string{id}, std::move(space), name_sha, desc_sha, op_nonce, durable_reservation };
    }

    auto build_single_write_payload(const google_easy_t& ctx, std::string_view id,
                                    const std::string& name_str, const std::string& content_str,
                                    bool durable_reservation)
        -> std::pair<std::string, blob_create_verify_t>
    {
        auto verify = create_verify(id, account_space(ctx), name_str, content_str, durable_reservation);
        auto data = upload_metadata(ctx, name_str, content_str);
        data["id"] = id;
        data["appProperties"] = nlohmann::json{{"lgoOp", verify.op_nonce}};
        return { data.dump(), std::move(verify) };
    }

    // JSON string literal. Base64URL content, the common case, needs no escaping.
    auto append_json_string(std::string& out, const std::string& text) -> void
    {
        const bool plain = std::ranges::all_of(text, [](unsigned char c)
            { return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '-' || c == '_'; });
        if (plain) out.append(1, '"').append(text).append(1, '"');
        else out += nlohmann::json(text).dump();
    }
}

auto blob_create_part(const std::string& id, const std::string& name, const std::string& content,
                      bool appdata, bool (*equivalent)(std::string_view, std::string_view))
    -> std::shared_ptr<const google_batch_part_t>
{
    auto verify = create_verify(id, appdata ? "appDataFolder" : "drive", name, content, true);
    // Same members in the same order as build_single_write_payload().
    std::string body;
    body.reserve(content.size() + name.size() * 2 + 192);
    body.append("{\"appProperties\":{\"lgoOp\":\"").append(verify.op_nonce).append("\"},\"description\":");
    append_json_string(body, content);
    body.append(",\"id\":");
    append_json_string(body, id);
    body.append(",\"name\":");
    append_json_string(body, name);
    if (appdata) body.append(",\"parents\":[\"appDataFolder\"]");
    body.append("}");
    http_request_t request;
    request.host_set(google_easy_t::default_api_host());
    request.method_set("POST");
    request.path_set("/drive/v3/files");
    request.query_set("fields", "id");
    request.header_set("Content-Type", "application/json; charset=UTF-8");
    request.body_set(std::move(body));
    return google_batch_t::part_make(std::move(request), std::move(verify), equivalent);
}

auto blob_upload(google_easy_t& easy, std::string name, std::string content) -> void
{
	easy.clear();
	easy.path_set("/drive/v3/files");
	easy.query_set("fields", "id");
	easy.header_set("Content-Type", "application/json; charset=UTF-8");
    easy.method_post
    (
        upload_metadata(easy,name,content).dump()
    );
    return;
}

auto blob_upload(google_batch_t& batch, std::string name, std::string content) -> void
{
    http_request_t& request{ batch.request_add_handle() };
    request.method_set("POST");
    request.path_set("/drive/v3/files");
    request.query_set("fields", "id");
    request.header_set("Content-Type", "application/json; charset=UTF-8");
    request.body_set
    (
        upload_metadata(batch,name,content).dump()
    );
    return;
}

auto blob_upload_run(google_easy_t& easy, std::string name, std::string content) -> std::string
{
	const auto preserved_deadline = easy.deadline();
	easy.clear();
	if (preserved_deadline != std::chrono::steady_clock::time_point{})
		easy.set_deadline(preserved_deadline);
	easy.path_set("/drive/v3/files");
	easy.query_set("fields", "id");
	easy.header_set("Content-Type", "application/json; charset=UTF-8");
    easy.method_post
    (
        upload_metadata(easy,name,content).dump()
    );
    easy.run();
	std::string response{ easy.payload() };
	return nlohmann::json::parse(response)["id"];
}

auto blob_generate_ids(google_easy_t& easy, std::size_t count, std::string space) -> void
{
    const auto clamped = std::clamp<std::size_t>(count, 1, 1000);
    easy.clear();
    if (space.empty()) space = account_space(easy);
    easy.path_set("/drive/v3/files/generateIds");
    easy.query_set("count", std::to_string(clamped));
    easy.query_set("space", space);
    easy.method_get();
}

auto blob_generate_ids_parse(std::string_view payload, std::string_view expected_space)
    -> std::vector<std::string>
{
    const auto data = nlohmann::json::parse(payload, nullptr, false);
    if (!data.is_object())
        throw std::runtime_error{ "Invalid generatedIds response." };
    if (const auto sp = data.find("space"); sp != data.end())
    {
        if (!sp->is_string() ||
            (!expected_space.empty() && sp->get_ref<const std::string&>() != expected_space))
            throw std::runtime_error{ "Invalid generatedIds response space." };
    }
    const auto ids_it = data.find("ids");
    if (ids_it == data.end() || !ids_it->is_array())
        throw std::runtime_error{ "Invalid generatedIds response ids." };
    std::vector<std::string> out;
    out.reserve(ids_it->size());
    std::unordered_set<std::string> seen;
    for (const auto& entry : *ids_it)
    {
        if (!entry.is_string())
            throw std::runtime_error{ "Invalid generatedIds entry type." };
        const auto& id = entry.get_ref<const std::string&>();
        if (id.empty() || id == "null" ||
            std::ranges::any_of(id, [](unsigned char c) { return c < 32 || c == '/' || c == '\\'; }))
            throw std::runtime_error{ "Invalid generatedIds entry value." };
        if (seen.insert(id).second) out.push_back(id);
    }
    if (out.empty())
        throw std::runtime_error{ "Empty generatedIds response." };
    return out;
}

auto blob_create_prepare(google_easy_t& easy, blob_opt_t blob, bool durable_reservation) -> void
{
    const auto name_str = blob.m_name ? blob.m_name->dump() : std::string{};
    const auto desc_str = blob.m_content ? blob.m_content->dump() : std::string{};
    auto [body, verify] = build_single_write_payload(easy, blob.m_id, name_str, desc_str, durable_reservation);
    easy.clear();
    easy.path_set("/drive/v3/files");
    easy.query_set("fields", "id");
    easy.header_set("Content-Type", "application/json; charset=UTF-8");
    easy.method_post(std::move(body));
    easy.set_create_verify(std::move(verify));
}

auto blob_create_prepare(google_easy_t& easy, blob_str_opt_t blob, bool durable_reservation) -> void
{
    const auto name_str = blob.m_name.value_or(std::string{});
    const auto desc_str = blob.m_content.value_or(std::string{});
    auto [body, verify] = build_single_write_payload(easy, blob.m_id, name_str, desc_str, durable_reservation);
    easy.clear();
    easy.path_set("/drive/v3/files");
    easy.query_set("fields", "id");
    easy.header_set("Content-Type", "application/json; charset=UTF-8");
    easy.method_post(std::move(body));
    easy.set_create_verify(std::move(verify));
}

auto blob_create_prepare(google_batch_t& batch, blob_opt_t blob, bool durable_reservation) -> void
{
    const auto name_str = blob.m_name ? blob.m_name->dump() : std::string{};
    const auto desc_str = blob.m_content ? blob.m_content->dump() : std::string{};
    auto [body, verify] = build_single_write_payload(batch, blob.m_id, name_str, desc_str, durable_reservation);
    const auto part_id = batch.request_add();
    http_request_t& request{ batch.request_get(part_id) };
    request.method_set("POST");
    request.path_set("/drive/v3/files");
    request.query_set("fields", "id");
    request.header_set("Content-Type", "application/json; charset=UTF-8");
    request.body_set(std::move(body));
    batch.set_part_create_verify(part_id, std::move(verify));
}

auto blob_create_prepare(google_batch_t& batch, blob_str_opt_t blob, bool durable_reservation) -> void
{
    const auto name_str = blob.m_name.value_or(std::string{});
    const auto desc_str = blob.m_content.value_or(std::string{});
    auto [body, verify] = build_single_write_payload(batch, blob.m_id, name_str, desc_str, durable_reservation);
    const auto part_id = batch.request_add();
    http_request_t& request{ batch.request_get(part_id) };
    request.method_set("POST");
    request.path_set("/drive/v3/files");
    request.query_set("fields", "id");
    request.header_set("Content-Type", "application/json; charset=UTF-8");
    request.body_set(std::move(body));
    batch.set_part_create_verify(part_id, std::move(verify));
}

auto blob_update(google_easy_t& easy, blob_opt_t blob) -> void
{
	easy.clear();
	easy.path_set("/drive/v3/files/" + blob.m_id);
    std::string field{};
	if (blob.m_name)
	{
		field += "name,";
	}
	if (blob.m_content)
	{
		field += "description,";
	}
	field.pop_back();
	easy.query_set("fields", field);
    nlohmann::json payload{};
    if (blob.m_name)
    {
        payload["name"] = blob.m_name.value().dump();
    }
    if (blob.m_content)
    {
        payload["description"] = blob.m_content.value().dump();
    }
    easy.header_set("Content-Type", "application/json; charset=UTF-8");
	easy.method_patch(payload.dump());
    return;
}

auto blob_update(google_easy_t& easy, blob_str_opt_t blob) -> void
{
	easy.clear();
	easy.path_set("/drive/v3/files/" + blob.m_id);
    std::string field{};
	if (blob.m_name)
	{
		field += "name,";
	}
	if (blob.m_content)
	{
		field += "description,";
	}
	field.pop_back();
	easy.query_set("fields", field);
    nlohmann::json payload{};
    if (blob.m_name)
    {
        payload["name"] = blob.m_name;
    }
    if (blob.m_content)
    {
        payload["description"] = blob.m_content;
    }
    easy.header_set("Content-Type", "application/json; charset=UTF-8");
	easy.method_patch(payload.dump());
	return;
}

auto blob_update(google_batch_t& batch, std::string id, std::string payload) -> void
{
    http_request_t& request{ batch.request_add_handle() };
    request.method_set("PATCH");
    request.path_set("/drive/v3/files/" + id);
    request.header_set("Content-Type", "application/json; charset=UTF-8");
    request.body_set(payload);
    return;
}

auto blob_update(google_batch_t& batch, blob_opt_t blob) -> void
{
    nlohmann::json body{};
    if (blob.m_name)
    {
        body["name"] = blob.m_name->dump();
    }
    if (blob.m_content)
    {
        body["description"] = blob.m_content->dump();
    }
    blob_update
    (
        batch,
        blob.m_id,
        body.dump()
    );
    return;
}

auto blob_update(google_batch_t& batch, blob_str_opt_t blob) -> void
{
    nlohmann::json body{};
    if (blob.m_name)
    {
        body["name"] = blob.m_name;
    }
    if (blob.m_content)
    {
        body["description"] = blob.m_content;
    }
    blob_update
    (
        batch,
        blob.m_id,
        body.dump()
    );
    return;
}

auto blob_update_run(google_easy_t& easy, blob_str_opt_t blob) -> void
{
	easy.clear();
	easy.path_set("/drive/v3/files/" + blob.m_id);
	easy.query_set("fields", "description");//...
    nlohmann::json payload{};
    if (blob.m_name)
    {
        payload["name"] = blob.m_name;
    }
    if (blob.m_content)
    {
        payload["description"] = blob.m_content;
    }
    easy.header_set("Content-Type", "application/json; charset=UTF-8");
    easy.method_patch(payload.dump());
	easy.run();
	return;
}

auto blob_update_name(google_easy_t& easy, std::string id, std::string name) -> void
{
    blob_update
    (
        easy,
        blob_str_opt_t
        {
            .m_id{ id },
            .m_name{ name }
        }
    );
    return;
}

auto blob_update_name_run(google_easy_t& easy, std::string id, std::string name) -> void
{
    blob_update_run
    (
        easy,
        blob_str_opt_t
        {
            .m_id{ id },
            .m_name{ name }
        }
    );
    return;
}

auto blob_update_content(google_easy_t& easy, std::string id, std::string content) -> void
{
    blob_update
    (
        easy,
        blob_str_opt_t
        {
            .m_id{ id },
            .m_content{ content }
        }
    );
    return;
}

auto blob_update_content_run(google_easy_t& easy, std::string id, std::string content) -> void
{
    blob_update_run
    (
        easy,
        blob_str_opt_t
        {
            .m_id{ id },
            .m_content{ content }
        }
    );
    return;
}

auto blob_exist_run(google_easy_t& easy, std::string id) -> bool
{
	easy.clear();
	easy.path_set("/drive/v3/files/" + id);
    easy.method_get();
    easy.run();
	std::string response{ easy.payload() };
	return !nlohmann::json::parse(response).contains("error");
}

auto blob_get(google_easy_t& easy, std::string id, std::string field) -> void
{
	easy.clear();
	easy.path_set("/drive/v3/files/" + id);
	easy.query_set("fields", field);
    easy.method_get();
    return;
}

auto blob_get(google_batch_t& batch, std::string id, std::string field) -> void
{
    http_request_t& request{ batch.request_add_handle() };
    request.method_set("GET");
    request.path_set("/drive/v3/files/" + id);
    request.query_set("fields", field);
    return;
}

auto blob_get_run(google_easy_t& easy, std::string id, std::string field) -> nlohmann::json
{
	easy.clear();
	easy.path_set("/drive/v3/files/" + id);
	easy.query_set("fields", field);
    easy.method_get();
    easy.run();
	std::string response{ easy.payload() };
    return nlohmann::json::parse(response);
}

auto blob_get_run(google_easy_t& easy, blob_boo_t blob) -> blob_data_str_t
{
	std::string field{};
	if (blob.m_name)
	{
		field += "name,";
	}
	if (blob.m_content)
	{
		field += "description,";
	}
	field.pop_back();
	//Use `=` instead of `{}`: `nlohmann::json{ expr }` invokes the `std::initializer_list` constructor
	//and wraps `expr` into a 1-element JSON array instead of copy/move-constructing the JSON value.
	nlohmann::json response = blob_get_run(easy, blob.m_id, field);
	blob_data_str_t out{};
	if (blob.m_name)
	{
		out.m_name = response["name"];
	}
	if (blob.m_content)
	{
		out.m_content = response["description"];
	}
	return out;
}

auto blob_get_name(google_easy_t& easy, std::string id) -> void
{
    blob_get(easy, id, "name");
    return;
}

auto blob_get_name_run(google_easy_t& easy, std::string id) -> std::string
{
    return blob_get_run(easy, id, "name")["name"];
}

auto blob_get_content(google_easy_t& easy, std::string id) -> void
{
    blob_get(easy, id, "description");
    return;
}

auto blob_get_content_run(google_easy_t& easy, std::string id) -> std::string
{
    return blob_get_run(easy, id, "description")["description"];
}
