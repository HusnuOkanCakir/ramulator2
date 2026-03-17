#include <algorithm>
#include <chrono>
#include <cmath>
#include <cctype>
#include <cstdlib>
#include <deque>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iomanip>
#include <limits>
#include <optional>
#include <regex>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

#include "frontend/frontend.h"
#include "base/exception.h"

namespace Ramulator {

namespace fs = std::filesystem;

class OnlineServingFrontend : public IFrontEnd, public Implementation {
  RAMULATOR_REGISTER_IMPLEMENTATION(IFrontEnd,
                                    OnlineServingFrontend,
                                    "OnlineServingFrontend",
                                    "Online LLM serving frontend with route scheduling and PIM command replay.")

 private:
  struct SourceRequest {
    int request_id = -1;
    double arrival_ms = 0.0;
    int context_tokens = 0;
    int generated_tokens = 0;
  };

  struct CostPoint {
    int lin = 0;
    int lout = 0;
    int bs = 1;
    double decode_e2e_ms = 0.0;
    double decode_gpu_ms = 0.0;
    double decode_pim_ms = 0.0;

    bool uses_pim() const { return decode_pim_ms > 0.0; }
  };

  struct LookupResult {
    const CostPoint* point = nullptr;
    int mapped_lin = 0;
    int mapped_lout = 0;
    int mapped_bs = 1;
    bool clipped_lin = false;
    bool clipped_lout = false;
  };

  struct RouteCandidate {
    std::string route;
    bool eligible = false;
    bool uses_pim = false;
    std::string reason;
    LookupResult lookup;

    double predicted_finish_ms = std::numeric_limits<double>::infinity();
    double predicted_gpu_wait_ms = 0.0;
    double predicted_pim_wait_ms = 0.0;
    double total_gpu_ms = 0.0;
    double total_pim_ms = 0.0;
  };

  struct RuntimeRequest {
    int request_id = -1;
    double arrival_ms = 0.0;
    int lin = 0;
    int lout = 0;

    std::string route;
    std::string state = "new";
    std::string route_decision_reason;
    std::string fallback_reason;

    bool uses_pim = false;
    int mapped_lin = 0;
    int mapped_lout = 0;
    bool clipped_lin = false;
    bool clipped_lout = false;

    double gpu_job_ms = 0.0;
    double pim_job_ms = 0.0;

    double first_token_time_ms = 0.0;
    double completion_time_ms = 0.0;
    double ttft_ms = 0.0;
    double e2e_ms = 0.0;
    double tbt_ms = 0.0;
  };

  struct TraceCommand {
    int type_id = -1;
    Addr_t addr = 0;
  };

  struct TemplateTrace {
    int lin = 0;
    std::vector<TraceCommand> commands;
  };

  struct ValidationJob {
    int request_idx = -1;
    int mapped_lin = 0;
    const TemplateTrace* trace = nullptr;
    size_t next_cmd_idx = 0;
    size_t sent = 0;
  };

  // Config
  std::string m_requests_csv;
  std::string m_requests_out_csv;
  std::string m_template_dir;
  std::string m_cost_gpu_csv;
  std::string m_cost_hybrid_csv;
  std::string m_gpu_route_name;
  std::string m_hybrid_route_name;
  std::string m_route_policy;
  std::string m_unsupported_policy;

  float m_pim_wait_threshold_ms = 1.0f;
  float m_arrival_time_scale = 1.0f;
  int m_lin_bucket = 1;
  int m_lout_bucket = 1;
  int m_batch_size = 1;

  // Inputs
  std::vector<SourceRequest> m_requests;
  std::unordered_map<std::string, std::vector<CostPoint>> m_cost_points;
  std::unordered_map<int, TemplateTrace> m_templates;

  // Runtime analytic scheduler state
  bool m_admission_done = false;
  double m_gpu_queue_free_ms = 0.0;
  double m_pim_queue_free_ms = 0.0;

  std::vector<RuntimeRequest> m_records;

  // Runtime command replay queue (validation/real command-path exercise)
  std::deque<ValidationJob> m_validation_queue;
  std::optional<ValidationJob> m_active_job;

  // Stats
  int s_total_requests = 0;
  int s_admitted_requests = 0;
  int s_completed_requests = 0;
  int s_dropped_requests = 0;
  int s_route_gpu = 0;
  int s_route_hybrid = 0;
  int s_route_fallback_count = 0;
  int s_clipped_lin_count = 0;
  int s_clipped_lout_count = 0;
  int s_real_pim_jobs_enqueued = 0;
  int s_real_pim_jobs_completed = 0;

  double s_makespan_ms = 0.0;
  double s_throughput_rps = 0.0;
  double s_throughput_tokps = 0.0;
  double s_gpu_util = 0.0;
  double s_pim_util = 0.0;

  double s_ttft_mean_ms = 0.0;
  double s_ttft_p95_ms = 0.0;
  double s_ttft_p99_ms = 0.0;
  double s_e2e_mean_ms = 0.0;
  double s_e2e_p95_ms = 0.0;
  double s_e2e_p99_ms = 0.0;
  double s_tbt_mean_ms = 0.0;
  double s_tbt_p95_ms = 0.0;
  double s_tbt_p99_ms = 0.0;

  double m_gpu_busy_ms = 0.0;
  double m_pim_busy_ms = 0.0;

  Logger_t m_logger;

 public:
  void init() override {
    m_requests_csv = param<std::string>("requests_csv").desc("Input request CSV path.").required();
    m_requests_out_csv = param<std::string>("requests_out_csv")
                           .desc("Per-request output CSV path.")
                           .default_val("cluster_outputs/online_serving_requests.csv");
    m_template_dir = param<std::string>("template_dir")
                       .desc("Directory of PIM attention template traces.")
                       .required();

    m_cost_gpu_csv = param<std::string>("cost_gpu_csv")
                       .desc("Cost table CSV for GPU-only route.")
                       .required();
    m_cost_hybrid_csv = param<std::string>("cost_hybrid_csv")
                          .desc("Cost table CSV for hybrid PIM+GPU route.")
                          .required();

    m_gpu_route_name = param<std::string>("gpu_route_name")
                         .desc("Logical route name for GPU-only mode.")
                         .default_val("gpu_only");
    m_hybrid_route_name = param<std::string>("hybrid_route_name")
                            .desc("Logical route name for PIM+GPU hybrid mode.")
                            .default_val("lpddr5_pim_bank");
    m_route_policy = param<std::string>("route_policy")
                       .desc("Route policy: min_finish or slack_then_finish.")
                       .default_val("min_finish");
    m_unsupported_policy = param<std::string>("unsupported_policy")
                             .desc("Shape policy: nearest/clip/drop.")
                             .default_val("clip");

    m_pim_wait_threshold_ms = param<float>("pim_wait_threshold_ms")
                                .desc("Reject PIM candidate above this wait.")
                                .default_val(1.0f);
    m_arrival_time_scale = param<float>("arrival_time_scale")
                             .desc("Scale for inter-arrival times.")
                             .default_val(1.0f);
    m_lin_bucket = param<int>("lin_bucket").desc("Lin bucketing.").default_val(1);
    m_lout_bucket = param<int>("lout_bucket").desc("Lout bucketing.").default_val(1);
    m_batch_size = param<int>("batch_size").desc("Cost-table batch size.").default_val(1);

    m_clock_ratio = param<uint>("clock_ratio").required();

    m_logger = Logging::create_logger("OnlineServingFrontend");

    load_requests();
    load_cost_tables();
    load_templates();

    s_total_requests = static_cast<int>(m_requests.size());
    m_logger->info("Loaded {} requests, {} templates.", s_total_requests, m_templates.size());
  }

  void tick() override {
    m_clk++;

    if (!m_admission_done) {
      process_all_admissions();
      m_admission_done = true;
    }

    pump_validation_jobs();
  }

  bool is_finished() override {
    return m_admission_done && m_validation_queue.empty() && !m_active_job.has_value();
  }

  void finalize() override {
    write_requests_csv();
    compute_summary_stats();
    IFrontEnd::finalize();
  }

  void print_stats(YAML::Emitter& emitter) override {
    emitter << YAML::Key << get_ifce_name();
    emitter << YAML::Value;
    emitter << YAML::BeginMap;

    emitter << YAML::Key << "impl" << YAML::Value << get_name();
    emitter << YAML::Key << "total_requests" << YAML::Value << s_total_requests;
    emitter << YAML::Key << "admitted_requests" << YAML::Value << s_admitted_requests;
    emitter << YAML::Key << "completed_requests" << YAML::Value << s_completed_requests;
    emitter << YAML::Key << "dropped_requests" << YAML::Value << s_dropped_requests;

    emitter << YAML::Key << "route_counts";
    emitter << YAML::Value;
    emitter << YAML::BeginMap;
    emitter << YAML::Key << m_gpu_route_name << YAML::Value << s_route_gpu;
    emitter << YAML::Key << m_hybrid_route_name << YAML::Value << s_route_hybrid;
    emitter << YAML::EndMap;

    emitter << YAML::Key << "route_fallback_count" << YAML::Value << s_route_fallback_count;
    emitter << YAML::Key << "mapping_clipped_lin_count" << YAML::Value << s_clipped_lin_count;
    emitter << YAML::Key << "mapping_clipped_lout_count" << YAML::Value << s_clipped_lout_count;

    emitter << YAML::Key << "real_pim_jobs_enqueued" << YAML::Value << s_real_pim_jobs_enqueued;
    emitter << YAML::Key << "real_pim_jobs_completed" << YAML::Value << s_real_pim_jobs_completed;

    emitter << YAML::Key << "makespan_ms" << YAML::Value << s_makespan_ms;
    emitter << YAML::Key << "throughput_rps" << YAML::Value << s_throughput_rps;
    emitter << YAML::Key << "throughput_tokps" << YAML::Value << s_throughput_tokps;
    emitter << YAML::Key << "gpu_util" << YAML::Value << s_gpu_util;
    emitter << YAML::Key << "pim_util" << YAML::Value << s_pim_util;

    emitter << YAML::Key << "ttft_mean_ms" << YAML::Value << s_ttft_mean_ms;
    emitter << YAML::Key << "ttft_p95_ms" << YAML::Value << s_ttft_p95_ms;
    emitter << YAML::Key << "ttft_p99_ms" << YAML::Value << s_ttft_p99_ms;
    emitter << YAML::Key << "e2e_mean_ms" << YAML::Value << s_e2e_mean_ms;
    emitter << YAML::Key << "e2e_p95_ms" << YAML::Value << s_e2e_p95_ms;
    emitter << YAML::Key << "e2e_p99_ms" << YAML::Value << s_e2e_p99_ms;
    emitter << YAML::Key << "tbt_mean_ms" << YAML::Value << s_tbt_mean_ms;
    emitter << YAML::Key << "tbt_p95_ms" << YAML::Value << s_tbt_p95_ms;
    emitter << YAML::Key << "tbt_p99_ms" << YAML::Value << s_tbt_p99_ms;

    emitter << YAML::EndMap;
    emitter << YAML::Newline;
  }

 private:
  static std::string trim(const std::string& s) {
    size_t b = 0;
    while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) {
      ++b;
    }
    if (b == s.size()) {
      return "";
    }
    size_t e = s.size() - 1;
    while (e > b && std::isspace(static_cast<unsigned char>(s[e]))) {
      --e;
    }
    return s.substr(b, e - b + 1);
  }

  static std::vector<std::string> split_csv_line(const std::string& line) {
    std::vector<std::string> out;
    std::string cur;
    bool in_quotes = false;

    for (char ch : line) {
      if (ch == '"') {
        in_quotes = !in_quotes;
        continue;
      }
      if (ch == ',' && !in_quotes) {
        out.push_back(trim(cur));
        cur.clear();
      } else {
        cur.push_back(ch);
      }
    }
    out.push_back(trim(cur));
    return out;
  }

  static std::string lower(std::string v) {
    std::transform(v.begin(), v.end(), v.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return v;
  }

  static int to_int(const std::string& s, int default_v = 0) {
    try {
      return std::stoi(trim(s));
    } catch (...) {
      return default_v;
    }
  }

  static double to_double(const std::string& s, double default_v = 0.0) {
    try {
      return std::stod(trim(s));
    } catch (...) {
      return default_v;
    }
  }

  static bool parse_timestamp_ms(const std::string& s, double& out_ms) {
    std::string v = trim(s);
    if (v.empty()) {
      return false;
    }

    // Numeric timestamp path.
    {
      char* end = nullptr;
      const double as_num = std::strtod(v.c_str(), &end);
      if (end != nullptr && *end == '\0') {
        out_ms = as_num;
        return true;
      }
    }

    std::string base = v;
    std::string frac;
    const size_t dot = v.find('.');
    if (dot != std::string::npos) {
      base = v.substr(0, dot);
      frac = v.substr(dot + 1);
    }

    std::tm tm = {};
    {
      std::istringstream ss(base);
      ss >> std::get_time(&tm, "%Y-%m-%d %H:%M:%S");
      if (ss.fail()) {
        std::istringstream ss2(base);
        ss2 >> std::get_time(&tm, "%Y-%m-%dT%H:%M:%S");
        if (ss2.fail()) {
          return false;
        }
      }
    }

    const std::time_t tt = std::mktime(&tm);
    if (tt < 0) {
      return false;
    }

    double frac_ms = 0.0;
    if (!frac.empty()) {
      std::string digits;
      for (char ch : frac) {
        if (std::isdigit(static_cast<unsigned char>(ch))) {
          digits.push_back(ch);
        } else {
          break;
        }
      }
      if (!digits.empty()) {
        while (digits.size() < 3) {
          digits.push_back('0');
        }
        if (digits.size() > 3) {
          digits.resize(3);
        }
        frac_ms = static_cast<double>(to_int(digits, 0));
      }
    }

    out_ms = static_cast<double>(tt) * 1000.0 + frac_ms;
    return true;
  }

  static int find_col(const std::unordered_map<std::string, int>& idx, const std::vector<std::string>& keys) {
    for (const auto& key : keys) {
      auto it = idx.find(lower(key));
      if (it != idx.end()) {
        return it->second;
      }
    }
    return -1;
  }

  void load_requests() {
    fs::path p(m_requests_csv);
    if (!fs::exists(p)) {
      throw ConfigurationError("OnlineServingFrontend: requests_csv {} does not exist", m_requests_csv);
    }

    std::ifstream in(p);
    if (!in.is_open()) {
      throw ConfigurationError("OnlineServingFrontend: cannot open requests_csv {}", m_requests_csv);
    }

    std::string header_line;
    if (!std::getline(in, header_line)) {
      throw ConfigurationError("OnlineServingFrontend: empty requests_csv {}", m_requests_csv);
    }

    const auto header = split_csv_line(header_line);
    std::unordered_map<std::string, int> col_idx;
    for (int i = 0; i < static_cast<int>(header.size()); ++i) {
      col_idx[lower(header[i])] = i;
    }

    const int c_ts = find_col(col_idx, {"TIMESTAMP", "timestamp"});
    const int c_arrival_ms = find_col(col_idx, {"arrival_ms", "ArrivalMs"});
    const int c_lin = find_col(col_idx, {"ContextTokens", "context_tokens", "lin", "Lin"});
    const int c_lout = find_col(col_idx, {"GeneratedTokens", "generated_tokens", "lout", "Lout"});

    if ((c_ts < 0 && c_arrival_ms < 0) || c_lin < 0 || c_lout < 0) {
      throw ConfigurationError("OnlineServingFrontend: requests_csv missing required columns");
    }

    std::vector<SourceRequest> parsed;
    parsed.reserve(4096);

    std::string line;
    int rid = 0;
    while (std::getline(in, line)) {
      if (trim(line).empty()) {
        continue;
      }
      const auto fields = split_csv_line(line);
      auto get_field = [&](int idx) -> std::string {
        if (idx < 0 || idx >= static_cast<int>(fields.size())) {
          return "";
        }
        return fields[idx];
      };

      double arrival_raw = 0.0;
      if (c_arrival_ms >= 0) {
        arrival_raw = to_double(get_field(c_arrival_ms), 0.0);
      } else {
        if (!parse_timestamp_ms(get_field(c_ts), arrival_raw)) {
          continue;
        }
      }

      const int lin = to_int(get_field(c_lin), 0);
      const int lout = to_int(get_field(c_lout), 0);

      SourceRequest req;
      req.request_id = rid++;
      req.arrival_ms = arrival_raw;
      req.context_tokens = lin;
      req.generated_tokens = lout;
      parsed.push_back(req);
    }

    if (parsed.empty()) {
      throw ConfigurationError("OnlineServingFrontend: requests_csv {} has no valid rows", m_requests_csv);
    }

    std::sort(parsed.begin(), parsed.end(), [](const SourceRequest& a, const SourceRequest& b) {
      if (a.arrival_ms == b.arrival_ms) {
        return a.request_id < b.request_id;
      }
      return a.arrival_ms < b.arrival_ms;
    });

    const double base_ms = parsed.front().arrival_ms;
    for (auto& req : parsed) {
      req.arrival_ms = (req.arrival_ms - base_ms) * static_cast<double>(m_arrival_time_scale);
      if (req.arrival_ms < 0) {
        req.arrival_ms = 0.0;
      }
    }

    m_requests = std::move(parsed);
  }

  void load_cost_table(const std::string& route_name, const std::string& csv_path) {
    fs::path p(csv_path);
    if (!fs::exists(p)) {
      throw ConfigurationError("OnlineServingFrontend: cost CSV {} does not exist", csv_path);
    }

    std::ifstream in(p);
    if (!in.is_open()) {
      throw ConfigurationError("OnlineServingFrontend: cannot open cost CSV {}", csv_path);
    }

    std::string header_line;
    if (!std::getline(in, header_line)) {
      throw ConfigurationError("OnlineServingFrontend: empty cost CSV {}", csv_path);
    }

    const auto header = split_csv_line(header_line);
    std::unordered_map<std::string, int> col_idx;
    for (int i = 0; i < static_cast<int>(header.size()); ++i) {
      col_idx[header[i]] = i;
      col_idx[lower(header[i])] = i;
    }

    auto get_col = [&](const std::string& key) -> int {
      auto it = col_idx.find(key);
      if (it != col_idx.end()) {
        return it->second;
      }
      auto it2 = col_idx.find(lower(key));
      if (it2 != col_idx.end()) {
        return it2->second;
      }
      return -1;
    };

    const int c_lin = get_col("Lin");
    const int c_lout = get_col("Lout");
    const int c_bs = get_col("bs");
    const int c_g_time = get_col("g_time (ms)");
    const int c_g_matmul = get_col("g_matmul");
    const int c_g_softmax = get_col("g_softmax");
    const int c_g_fc = get_col("g_fc");
    const int c_g_etc = get_col("g_etc");
    const int c_g2g = get_col("g2g_comm");
    const int c_c2g = get_col("c2g_comm");

    if (c_lin < 0 || c_lout < 0 || c_bs < 0 || c_g_time < 0 || c_g_matmul < 0 || c_g_fc < 0 ||
        c_g_etc < 0 || c_g2g < 0 || c_c2g < 0 || c_g_softmax < 0) {
      throw ConfigurationError("OnlineServingFrontend: missing required columns in {}", csv_path);
    }

    auto get_field = [](const std::vector<std::string>& fields, int idx) -> std::string {
      if (idx < 0 || idx >= static_cast<int>(fields.size())) {
        return "";
      }
      return fields[idx];
    };

    std::vector<CostPoint> points;
    points.reserve(4096);

    std::string line;
    while (std::getline(in, line)) {
      if (trim(line).empty()) {
        continue;
      }

      const auto fields = split_csv_line(line);
      CostPoint pnt;
      pnt.lin = to_int(get_field(fields, c_lin), 0);
      pnt.lout = to_int(get_field(fields, c_lout), 0);
      pnt.bs = to_int(get_field(fields, c_bs), 1);

      const double g_time = to_double(get_field(fields, c_g_time), 0.0);
      if (route_name == m_gpu_route_name) {
        pnt.decode_gpu_ms = g_time;
        pnt.decode_pim_ms = 0.0;
      } else {
        pnt.decode_gpu_ms = to_double(get_field(fields, c_g_fc), 0.0) + to_double(get_field(fields, c_g_etc), 0.0) +
                            to_double(get_field(fields, c_g2g), 0.0);
        pnt.decode_pim_ms = to_double(get_field(fields, c_g_matmul), 0.0) +
                            to_double(get_field(fields, c_g_softmax), 0.0) +
                            to_double(get_field(fields, c_c2g), 0.0);

        if (pnt.decode_gpu_ms <= 0.0 && pnt.decode_pim_ms <= 0.0) {
          pnt.decode_gpu_ms = g_time;
          pnt.decode_pim_ms = 0.0;
        }
      }
      pnt.decode_e2e_ms = std::max(g_time, std::max(pnt.decode_gpu_ms, pnt.decode_pim_ms));

      if (pnt.lin > 0 && pnt.lout > 0) {
        points.push_back(pnt);
      }
    }

    if (points.empty()) {
      throw ConfigurationError("OnlineServingFrontend: no valid rows in {}", csv_path);
    }

    m_cost_points[route_name] = std::move(points);
  }

  void load_cost_tables() {
    load_cost_table(m_gpu_route_name, m_cost_gpu_csv);
    load_cost_table(m_hybrid_route_name, m_cost_hybrid_csv);
  }

  void load_templates() {
    fs::path root(m_template_dir);
    if (!fs::exists(root)) {
      throw ConfigurationError("OnlineServingFrontend: template_dir {} does not exist", m_template_dir);
    }

    const std::unordered_map<std::string, int> req_map = {
        {"PIM_MAC_AB", Request::Type::PIM_MAC_AB},
        {"PIM_MAC_SB", Request::Type::PIM_MAC_SB},
        {"PIM_MAC_PB", Request::Type::PIM_MAC_PB},
        {"PIM_WR_GB", Request::Type::PIM_WR_GB},
        {"PIM_MV_SB", Request::Type::PIM_MV_SB},
        {"PIM_MV_GB", Request::Type::PIM_MV_GB},
        {"PIM_SFM", Request::Type::PIM_SFM},
        {"PIM_SET_MODEL", Request::Type::PIM_SET_MODEL},
        {"PIM_SET_HEAD", Request::Type::PIM_SET_HEAD},
        {"PIM_BARRIER", Request::Type::PIM_BARRIER},
    };

    std::regex lin_regex("lin[_-]?([0-9]+)");
    std::regex first_num("([0-9]+)");

    for (const auto& entry : fs::directory_iterator(root)) {
      if (!entry.is_regular_file()) {
        continue;
      }
      if (entry.path().extension() != ".trace") {
        continue;
      }

      const std::string fname = entry.path().filename().string();
      int lin = -1;

      {
        std::smatch m;
        if (std::regex_search(fname, m, lin_regex) && m.size() > 1) {
          lin = to_int(m[1].str(), -1);
        } else if (std::regex_search(fname, m, first_num) && m.size() > 1) {
          lin = to_int(m[1].str(), -1);
        }
      }

      if (lin <= 0) {
        continue;
      }

      std::ifstream in(entry.path());
      if (!in.is_open()) {
        continue;
      }

      TemplateTrace tpl;
      tpl.lin = lin;

      std::string line;
      while (std::getline(in, line)) {
        if (trim(line).empty()) {
          continue;
        }
        std::vector<std::string> toks;
        std::stringstream ss(line);
        std::string tok;
        while (ss >> tok) {
          toks.push_back(tok);
        }
        if (toks.size() != 2) {
          continue;
        }

        auto it = req_map.find(toks[0]);
        if (it == req_map.end()) {
          continue;
        }

        Addr_t addr = 0;
        const std::string addr_tok = toks[1];
        try {
          if (addr_tok.rfind("0x", 0) == 0 || addr_tok.rfind("0X", 0) == 0) {
            addr = static_cast<Addr_t>(std::stoll(addr_tok.substr(2), nullptr, 16));
          } else {
            addr = static_cast<Addr_t>(std::stoll(addr_tok));
          }
        } catch (...) {
          continue;
        }

        tpl.commands.push_back({it->second, addr});
      }

      if (!tpl.commands.empty()) {
        m_templates[lin] = std::move(tpl);
      }
    }

    if (m_templates.empty()) {
      throw ConfigurationError("OnlineServingFrontend: no template traces found in {}", m_template_dir);
    }
  }

  int bucket(int value, int bucket_size) const {
    if (bucket_size <= 1) {
      return value;
    }
    const double r = static_cast<double>(value) / static_cast<double>(bucket_size);
    int b = static_cast<int>(std::round(r)) * bucket_size;
    return std::max(1, b);
  }

  std::optional<LookupResult> lookup_cost(const std::string& route, int lin, int lout, int bs) const {
    auto rit = m_cost_points.find(route);
    if (rit == m_cost_points.end() || rit->second.empty()) {
      return std::nullopt;
    }

    const auto& points = rit->second;
    int target_lin = bucket(std::max(1, lin), m_lin_bucket);
    int target_lout = bucket(std::max(1, lout), m_lout_bucket);
    const int target_bs = std::max(1, bs);

    bool clipped_lin = false;
    bool clipped_lout = false;

    if (m_unsupported_policy == "clip") {
      int min_lin = points.front().lin;
      int max_lin = points.front().lin;
      int min_lout = points.front().lout;
      int max_lout = points.front().lout;
      for (const auto& p : points) {
        min_lin = std::min(min_lin, p.lin);
        max_lin = std::max(max_lin, p.lin);
        min_lout = std::min(min_lout, p.lout);
        max_lout = std::max(max_lout, p.lout);
      }
      const int new_lin = std::min(std::max(target_lin, min_lin), max_lin);
      const int new_lout = std::min(std::max(target_lout, min_lout), max_lout);
      clipped_lin = (new_lin != target_lin);
      clipped_lout = (new_lout != target_lout);
      target_lin = new_lin;
      target_lout = new_lout;
    }

    for (const auto& p : points) {
      if (p.lin == target_lin && p.lout == target_lout && p.bs == target_bs) {
        LookupResult out;
        out.point = &p;
        out.mapped_lin = p.lin;
        out.mapped_lout = p.lout;
        out.mapped_bs = p.bs;
        out.clipped_lin = clipped_lin;
        out.clipped_lout = clipped_lout;
        return out;
      }
    }

    if (m_unsupported_policy == "drop") {
      return std::nullopt;
    }

    const CostPoint* best = nullptr;
    int best_d = std::numeric_limits<int>::max();
    int best_bs_d = std::numeric_limits<int>::max();
    int best_sum = std::numeric_limits<int>::max();

    for (const auto& p : points) {
      const int d = std::abs(p.lin - target_lin) + std::abs(p.lout - target_lout);
      const int bs_d = std::abs(p.bs - target_bs);
      const int sum = p.lin + p.lout;
      if (d < best_d || (d == best_d && bs_d < best_bs_d) || (d == best_d && bs_d == best_bs_d && sum < best_sum)) {
        best = &p;
        best_d = d;
        best_bs_d = bs_d;
        best_sum = sum;
      }
    }

    if (best == nullptr) {
      return std::nullopt;
    }

    LookupResult out;
    out.point = best;
    out.mapped_lin = best->lin;
    out.mapped_lout = best->lout;
    out.mapped_bs = best->bs;
    out.clipped_lin = clipped_lin || (best->lin != target_lin);
    out.clipped_lout = clipped_lout || (best->lout != target_lout);
    return out;
  }

  bool has_template_for_lin(int lin) const {
    return m_templates.find(lin) != m_templates.end();
  }

  std::vector<RouteCandidate> build_candidates(const SourceRequest& req) const {
    std::vector<RouteCandidate> cands;
    cands.reserve(2);

    const std::vector<std::string> routes = {m_gpu_route_name, m_hybrid_route_name};
    const int token_count = std::max(1, req.generated_tokens);

    for (const auto& route : routes) {
      RouteCandidate cand;
      cand.route = route;
      cand.uses_pim = (route == m_hybrid_route_name);

      auto lookup = lookup_cost(route, req.context_tokens, req.generated_tokens, m_batch_size);
      if (!lookup.has_value()) {
        cand.eligible = false;
        cand.reason = "no_cost_point";
        cands.push_back(cand);
        continue;
      }
      cand.lookup = *lookup;

      const auto* p = cand.lookup.point;
      cand.total_gpu_ms = static_cast<double>(token_count) * p->decode_gpu_ms;
      cand.total_pim_ms = cand.uses_pim ? static_cast<double>(token_count) * p->decode_pim_ms : 0.0;

      cand.predicted_gpu_wait_ms = std::max(0.0, m_gpu_queue_free_ms - req.arrival_ms);
      cand.predicted_pim_wait_ms = 0.0;
      if (cand.uses_pim) {
        cand.predicted_pim_wait_ms = std::max(0.0, m_pim_queue_free_ms - req.arrival_ms);
        if (cand.predicted_pim_wait_ms > static_cast<double>(m_pim_wait_threshold_ms)) {
          cand.eligible = false;
          cand.reason = "pim_threshold";
          cands.push_back(cand);
          continue;
        }
        if (!has_template_for_lin(cand.lookup.mapped_lin)) {
          cand.eligible = false;
          cand.reason = "template_missing";
          cands.push_back(cand);
          continue;
        }
      }

      const double finish = req.arrival_ms +
                            (cand.uses_pim
                                 ? std::max(cand.predicted_gpu_wait_ms + cand.total_gpu_ms,
                                            cand.predicted_pim_wait_ms + cand.total_pim_ms)
                                 : (cand.predicted_gpu_wait_ms + cand.total_gpu_ms));
      cand.predicted_finish_ms = finish;
      cand.eligible = true;
      cand.reason = "eligible";
      cands.push_back(cand);
    }

    return cands;
  }

  const RouteCandidate* choose_candidate(const std::vector<RouteCandidate>& cands) const {
    const RouteCandidate* best = nullptr;

    // Keep hook for slack_then_finish, but v1 uses min_finish behavior.
    const bool prefer_gpu_on_tie = true;

    for (const auto& c : cands) {
      if (!c.eligible) {
        continue;
      }
      if (best == nullptr) {
        best = &c;
        continue;
      }

      if (c.predicted_finish_ms < best->predicted_finish_ms) {
        best = &c;
        continue;
      }
      if (c.predicted_finish_ms == best->predicted_finish_ms && prefer_gpu_on_tie) {
        if (!c.uses_pim && best->uses_pim) {
          best = &c;
          continue;
        }
      }
    }

    if (best != nullptr) {
      return best;
    }

    // Fallback: any eligible GPU route even if PIM threshold filtered hybrid.
    for (const auto& c : cands) {
      if (c.route == m_gpu_route_name) {
        return c.eligible ? &c : nullptr;
      }
    }
    return nullptr;
  }

  void enqueue_validation_job(int req_idx, int mapped_lin) {
    auto it = m_templates.find(mapped_lin);
    if (it == m_templates.end()) {
      return;
    }

    ValidationJob job;
    job.request_idx = req_idx;
    job.mapped_lin = mapped_lin;
    job.trace = &it->second;
    m_validation_queue.push_back(job);
    s_real_pim_jobs_enqueued++;
  }

  void process_all_admissions() {
    m_records.clear();
    m_records.reserve(m_requests.size());

    for (const auto& src : m_requests) {
      RuntimeRequest rec;
      rec.request_id = src.request_id;
      rec.arrival_ms = src.arrival_ms;
      rec.lin = src.context_tokens;
      rec.lout = src.generated_tokens;

      if (src.context_tokens <= 0 || src.generated_tokens <= 0) {
        rec.state = "dropped";
        rec.fallback_reason = "invalid_shape";
        s_dropped_requests++;
        m_records.push_back(rec);
        continue;
      }

      const auto cands = build_candidates(src);
      const RouteCandidate* chosen = choose_candidate(cands);
      if (chosen == nullptr || !chosen->eligible) {
        rec.state = "dropped";
        rec.fallback_reason = "no_eligible_route";
        s_dropped_requests++;
        m_records.push_back(rec);
        continue;
      }

      rec.route = chosen->route;
      rec.route_decision_reason = (m_route_policy == "slack_then_finish") ? "slack_then_finish(min_finish_v1)" : "min_finish";
      rec.uses_pim = chosen->uses_pim;
      rec.mapped_lin = chosen->lookup.mapped_lin;
      rec.mapped_lout = chosen->lookup.mapped_lout;
      rec.clipped_lin = chosen->lookup.clipped_lin;
      rec.clipped_lout = chosen->lookup.clipped_lout;

      if (rec.clipped_lin) {
        s_clipped_lin_count++;
      }
      if (rec.clipped_lout) {
        s_clipped_lout_count++;
      }

      // Track explicit fallback-to-GPU cases due to hybrid rejection.
      if (rec.route == m_gpu_route_name) {
        for (const auto& cand : cands) {
          if (cand.route == m_hybrid_route_name && !cand.eligible) {
            s_route_fallback_count++;
            rec.fallback_reason = cand.reason;
            rec.route_decision_reason = "fallback_gpu_due_to_" + cand.reason;
            break;
          }
        }
      }

      const int token_count = std::max(1, src.generated_tokens);
      const auto* p = chosen->lookup.point;

      // Analytic GPU queue occupancy.
      const double gpu_start = std::max(src.arrival_ms, m_gpu_queue_free_ms);
      const double gpu_one = p->decode_gpu_ms;
      const double gpu_total = static_cast<double>(token_count) * gpu_one;
      const double gpu_end = gpu_start + gpu_total;
      m_gpu_queue_free_ms = gpu_end;
      m_gpu_busy_ms += gpu_total;
      rec.gpu_job_ms = gpu_total;

      if (!chosen->uses_pim) {
        const double first_abs = gpu_start + gpu_one;
        const double done_abs = gpu_end;

        rec.first_token_time_ms = first_abs;
        rec.completion_time_ms = done_abs;
      } else {
        // Analytic PIM queue occupancy (single PIM queue).
        const double pim_start = std::max(src.arrival_ms, m_pim_queue_free_ms);
        const double pim_one = p->decode_pim_ms;
        const double pim_total = static_cast<double>(token_count) * pim_one;
        const double pim_end = pim_start + pim_total;

        m_pim_queue_free_ms = pim_end;
        m_pim_busy_ms += pim_total;
        rec.pim_job_ms = pim_total;

        const double first_abs = std::max(gpu_start + gpu_one, pim_start + pim_one);
        const double done_abs = std::max(gpu_end, pim_end);
        rec.first_token_time_ms = first_abs;
        rec.completion_time_ms = done_abs;

        enqueue_validation_job(static_cast<int>(m_records.size()), rec.mapped_lin);
      }

      rec.ttft_ms = std::max(0.0, rec.first_token_time_ms - rec.arrival_ms);
      rec.e2e_ms = std::max(0.0, rec.completion_time_ms - rec.arrival_ms);
      if (token_count > 1) {
        rec.tbt_ms = std::max(0.0, (rec.e2e_ms - rec.ttft_ms) / static_cast<double>(token_count - 1));
      } else {
        rec.tbt_ms = rec.ttft_ms;
      }

      rec.state = "done";

      s_admitted_requests++;
      s_completed_requests++;
      if (rec.route == m_gpu_route_name) {
        s_route_gpu++;
      } else {
        s_route_hybrid++;
      }
      s_makespan_ms = std::max(s_makespan_ms, rec.completion_time_ms);

      m_records.push_back(rec);
    }
  }

  void start_next_validation_job_if_needed() {
    if (m_active_job.has_value() || m_validation_queue.empty()) {
      return;
    }
    m_active_job = m_validation_queue.front();
    m_validation_queue.pop_front();
  }

  void pump_validation_jobs() {
    start_next_validation_job_if_needed();
    if (!m_active_job.has_value()) {
      return;
    }

    // Push as many commands as the memory system accepts this tick.
    while (m_active_job->next_cmd_idx < m_active_job->trace->commands.size()) {
      const auto& cmd = m_active_job->trace->commands[m_active_job->next_cmd_idx];
      Request req(cmd.addr, cmd.type_id);
      const bool ok = m_memory_system->send(req);
      if (!ok) {
        break;
      }
      m_active_job->next_cmd_idx++;
      m_active_job->sent++;
    }

    if (m_active_job->next_cmd_idx == m_active_job->trace->commands.size()) {
      s_real_pim_jobs_completed++;
      m_active_job.reset();
      start_next_validation_job_if_needed();
    }
  }

  static double percentile(std::vector<double> vals, double q) {
    if (vals.empty()) {
      return 0.0;
    }
    std::sort(vals.begin(), vals.end());
    if (vals.size() == 1) {
      return vals[0];
    }
    const double pos = q * static_cast<double>(vals.size() - 1);
    const size_t lo = static_cast<size_t>(std::floor(pos));
    const size_t hi = static_cast<size_t>(std::ceil(pos));
    if (lo == hi) {
      return vals[lo];
    }
    const double w = pos - static_cast<double>(lo);
    return vals[lo] * (1.0 - w) + vals[hi] * w;
  }

  static double mean(const std::vector<double>& vals) {
    if (vals.empty()) {
      return 0.0;
    }
    double s = 0.0;
    for (double v : vals) {
      s += v;
    }
    return s / static_cast<double>(vals.size());
  }

  void compute_summary_stats() {
    const int done = s_completed_requests;
    if (done == 0) {
      return;
    }

    std::vector<double> ttft;
    std::vector<double> e2e;
    std::vector<double> tbt;
    ttft.reserve(done);
    e2e.reserve(done);
    tbt.reserve(done);

    int total_tokens = 0;
    for (const auto& r : m_records) {
      if (r.state != "done") {
        continue;
      }
      ttft.push_back(r.ttft_ms);
      e2e.push_back(r.e2e_ms);
      tbt.push_back(r.tbt_ms);
      total_tokens += std::max(0, r.lout);
      s_makespan_ms = std::max(s_makespan_ms, r.completion_time_ms);
    }

    if (s_makespan_ms > 0.0) {
      s_throughput_rps = static_cast<double>(done) * 1000.0 / s_makespan_ms;
      s_throughput_tokps = static_cast<double>(total_tokens) * 1000.0 / s_makespan_ms;
      s_gpu_util = std::min(1.0, m_gpu_busy_ms / s_makespan_ms);
      s_pim_util = std::min(1.0, m_pim_busy_ms / s_makespan_ms);
    }

    s_ttft_mean_ms = mean(ttft);
    s_ttft_p95_ms = percentile(ttft, 0.95);
    s_ttft_p99_ms = percentile(ttft, 0.99);

    s_e2e_mean_ms = mean(e2e);
    s_e2e_p95_ms = percentile(e2e, 0.95);
    s_e2e_p99_ms = percentile(e2e, 0.99);

    s_tbt_mean_ms = mean(tbt);
    s_tbt_p95_ms = percentile(tbt, 0.95);
    s_tbt_p99_ms = percentile(tbt, 0.99);
  }

  void write_requests_csv() const {
    fs::path out(m_requests_out_csv);
    if (!out.parent_path().empty()) {
      fs::create_directories(out.parent_path());
    }

    std::ofstream of(out);
    if (!of.is_open()) {
      return;
    }

    of << "request_id,arrival_ms,lin,lout,route,state,ttft_ms,e2e_ms,tbt_ms,pim_job_ms,gpu_job_ms,mapped_lin,mapped_lout,clipped_lin,clipped_lout,route_decision_reason,fallback_reason\n";
    of << std::fixed << std::setprecision(6);
    for (const auto& r : m_records) {
      of << r.request_id << ',' << r.arrival_ms << ',' << r.lin << ',' << r.lout << ',' << r.route << ',' << r.state << ','
         << r.ttft_ms << ',' << r.e2e_ms << ',' << r.tbt_ms << ',' << r.pim_job_ms << ',' << r.gpu_job_ms << ','
         << r.mapped_lin << ',' << r.mapped_lout << ',' << (r.clipped_lin ? 1 : 0) << ',' << (r.clipped_lout ? 1 : 0) << ','
         << r.route_decision_reason << ',' << r.fallback_reason << '\n';
    }
  }
};

}  // namespace Ramulator
