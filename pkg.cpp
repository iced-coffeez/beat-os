// pkg.cpp -- C++17 port of iced's beat!os package manager (Java, class pkg,
// v0.01 Prerelease). Faithful transpile, not a redesign: same commands,
// same .bpk package format (legacy .boxpkg accepted on local install),
// same repo, same registry, same messages where reasonable.
//
// Design/format credit: iced. This port: Muse.
//
// Build: g++ -O2 -std=c++17 pkg.cpp -o pkg -lcrypto -lz
// HTTP is done by shelling out to busybox wget (already in the image).
// Zip extraction is hand-written on top of zlib inflate (stored + deflate).
// RSA SHA256 signature verification via OpenSSL libcrypto.
//
// Testability: PKG_ROOT_PREFIX env var is prepended to /etc/pkg, /var/pkg,
// /bin, /lib, /lib64 and /tmp paths. Unset/empty = real behavior.
//
// sorry for vibe coding

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <zlib.h>
#include <openssl/bio.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509.h>

namespace fs = std::filesystem;

// ---------------------------------------------------------------- globals
// Java: static String version / static boolean local / static boolean debug
static const std::string VERSION = "v0.01 Prerelease";
static bool localInstall = false;   // Java: local
static bool debugFlag = false;      // Java: debug

static std::string rootPrefix() {
    const char* p = std::getenv("PKG_ROOT_PREFIX");
    if (!p || !*p) return "";
    std::string s(p);
    while (s.size() > 1 && s.back() == '/') s.pop_back();
    if (s == "/") return "";
    return s;
}
// Prepend PKG_ROOT_PREFIX to an absolute system path.
static std::string P(const std::string& absPath) { return rootPrefix() + absPath; }

// ---------------------------------------------------------------- helpers
static std::string trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && std::isspace((unsigned char)s[a])) a++;
    while (b > a && std::isspace((unsigned char)s[b - 1])) b--;
    return s.substr(a, b - a);
}
static bool startsWith(const std::string& s, const std::string& p) {
    return s.size() >= p.size() && s.compare(0, p.size(), p) == 0;
}
static bool endsWith(const std::string& s, const std::string& p) {
    return s.size() >= p.size() && s.compare(s.size() - p.size(), p.size(), p) == 0;
}
static std::string toLower(std::string s) {
    for (auto& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}
static bool readFileBytes(const std::string& path, std::vector<unsigned char>& out) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    return true;
}
static bool readLines(const std::string& path, std::vector<std::string>& out) {
    std::ifstream in(path);
    if (!in) return false;
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        out.push_back(line);
    }
    return true;
}
static bool writeFileBytes(const std::string& path, const unsigned char* data, size_t len) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out.write((const char*)data, (std::streamsize)len);
    return (bool)out;
}

// Run a process inheriting stdio (Java ProcessBuilder.inheritIO().waitFor()).
static int runProcess(const std::vector<std::string>& argv, bool quietStderr = false) {
    pid_t pid = fork();
    if (pid == 0) {
        if (quietStderr) {
            int devnull = open("/dev/null", O_WRONLY);
            if (devnull >= 0) { dup2(devnull, STDERR_FILENO); close(devnull); }
        }
        std::vector<char*> a;
        for (auto& s : argv) a.push_back(const_cast<char*>(s.c_str()));
        a.push_back(nullptr);
        execvp(a[0], a.data());
        _exit(127);
    }
    if (pid < 0) return -1;
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) { /* retry */ }
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    return -1;
}

// Run a process capturing stdout (for wget). Returns exit code, -1 on spawn fail.
static int runCapture(const std::vector<std::string>& argv, std::string& out) {
    int pipefd[2];
    if (pipe(pipefd) != 0) return -1;
    pid_t pid = fork();
    if (pid == 0) {
        dup2(pipefd[1], STDOUT_FILENO);
        // wget yaps on stderr (TLS notes, 206 "errors"); pkg reports its
        // own errors, so keep the child's stderr out of the terminal.
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) { dup2(devnull, STDERR_FILENO); close(devnull); }
        close(pipefd[0]); close(pipefd[1]);
        std::vector<char*> a;
        for (auto& s : argv) a.push_back(const_cast<char*>(s.c_str()));
        a.push_back(nullptr);
        execvp(a[0], a.data());
        _exit(127);
    }
    close(pipefd[1]);
    if (pid < 0) { close(pipefd[0]); return -1; }
    char buf[4096];
    ssize_t n;
    while ((n = read(pipefd[0], buf, sizeof(buf))) > 0) out.append(buf, (size_t)n);
    close(pipefd[0]);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) { /* retry */ }
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    return -1;
}

// ---------------------------------------------------------------- base64
// Hand-written decoder (Java: Base64.getDecoder().decode).
// Ignores whitespace; returns false on invalid input.
static bool base64Decode(const std::string& in, std::vector<unsigned char>& out) {
    static const std::string tbl =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    int val = 0, valb = -8;
    out.clear();
    for (char ch : in) {
        if (std::isspace((unsigned char)ch)) continue;
        if (ch == '=') break;
        size_t pos = tbl.find(ch);
        if (pos == std::string::npos) return false;
        val = (val << 6) | (int)pos;
        valb += 6;
        if (valb >= 0) {
            out.push_back((unsigned char)((val >> valb) & 0xFF));
            val &= (1 << valb) - 1;
            valb -= 8;
        }
    }
    return true;
}

// ---------------------------------------------------------------- HTTP via busybox wget
// Java: HttpClient with followRedirects(ALWAYS), header User-Agent: beat-pkg.
// busybox wget follows redirects by default; -U sets the agent, --header adds
// Range. No status-code API, so failure maps to 404 (callers only branch on
// 404 vs success). CA bundle shipped in image at /etc/ssl/certs/ if present.
static std::vector<std::string> wgetBase() {
    // busybox wget has no --ca-certificate; ssl_client reads the CA bundle
    // from /etc/ssl/certs/ca-certificates.crt by default.
    // --no-check-certificate: BusyBox wget cannot validate certs anyway and
    // prints "note: TLS certificate validation not implemented" on every
    // HTTPS request unless this flag is passed. Package trust comes from
    // the repo signing key, not TLS.
    return {"wget", "-q", "--no-check-certificate", "-U", "beat-pkg"};
}
// GET with Range header; returns HTTP status (404 on any failure), body in out.
static int httpGetRange(const std::string& url, const std::string& range, std::string& body) {
    auto a = wgetBase();
    a.insert(a.end(), {"--header=Range: " + range, "-O", "-", url});
    int rc = runCapture(a, body);
    // BusyBox wget treats HTTP 206 Partial Content as an error and exits
    // nonzero even though it delivered the requested bytes. If the body
    // came back with the package version line, the range request worked.
    if (rc == 0 || startsWith(trim(body), "version=")) return 200;
    return 404;
}
// HEAD-ish check via spider; returns 200 or 404.
static int httpHead(const std::string& url) {
    auto a = wgetBase();
    a.insert(a.end(), {"--spider", url});
    std::string out;
    return runCapture(a, out) == 0 ? 200 : 404;
}
// GET to file (Java BodyHandlers.ofFile). Returns true on wget success.
static bool httpDownload(const std::string& url, const std::string& dest) {
    auto a = wgetBase();
    a.insert(a.end(), {"-O", dest, url});
    return runProcess(a, true) == 0;  // quiet wget stderr
}

// ---------------------------------------------------------------- zip extraction
// Java: ZipInputStream. Here: parse the End Of Central Directory + central
// directory (handles data descriptors), then local headers for data offsets.
// Supports stored (0) and deflate (8) via zlib raw inflate. No zip64.
static uint16_t rd16(const unsigned char* p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t rd32(const unsigned char* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static bool inflateRaw(const unsigned char* in, size_t inLen,
                       std::vector<unsigned char>& out, size_t expected) {
    out.resize(expected);
    z_stream zs{};
    zs.next_in = const_cast<Bytef*>(in);
    zs.avail_in = (uInt)inLen;
    zs.next_out = out.data();
    zs.avail_out = (uInt)out.size();
    if (inflateInit2(&zs, -MAX_WBITS) != Z_OK) return false;
    int rc = inflate(&zs, Z_FINISH);
    inflateEnd(&zs);
    return (rc == Z_STREAM_END || rc == Z_OK || rc == Z_BUF_ERROR) &&
           zs.total_out == expected;
}

// Extract zipFile into extractDir. Returns false on hard failure.
// SAFETY DEVIATION (documented): entries whose normalized path escapes
// extractDir (zip-slip) are rejected; symlink entries are skipped.
static bool unzip(const std::string& zipPath, const std::string& extractDir) {
    std::vector<unsigned char> z;
    if (!readFileBytes(zipPath, z) || z.size() < 22) return false;

    // Find End Of Central Directory record (scan last 64KiB + 22).
    size_t eocd = SIZE_MAX;
    size_t scan = std::min<size_t>(z.size(), 65557);
    for (size_t i = z.size() - 22 + 1; i-- > z.size() - scan;) {
        if (rd32(&z[i]) == 0x06054b50) { eocd = i; break; }
        if (i == 0) break;
    }
    if (eocd == SIZE_MAX) return false;
    uint16_t entries = rd16(&z[eocd + 10]);
    uint32_t cdOffset = rd32(&z[eocd + 16]);

    std::error_code ec;
    fs::create_directories(extractDir, ec);
    fs::path base = fs::weakly_canonical(fs::path(extractDir));

    size_t p = cdOffset;
    for (int i = 0; i < entries; i++) {
        if (p + 46 > z.size() || rd32(&z[p]) != 0x02014b50) return false;
        uint16_t method = rd16(&z[p + 10]);
        uint32_t crc = rd32(&z[p + 16]);
        uint32_t compSize = rd32(&z[p + 20]);
        uint32_t uncompSize = rd32(&z[p + 24]);
        uint16_t nameLen = rd16(&z[p + 28]);
        uint16_t extraLen = rd16(&z[p + 30]);
        uint16_t commentLen = rd16(&z[p + 32]);
        uint32_t extAttrs = rd32(&z[p + 38]);
        uint32_t localOffset = rd32(&z[p + 42]);
        if (p + 46 + nameLen > z.size()) return false;
        std::string name((const char*)&z[p + 46], nameLen);
        p += 46 + nameLen + extraLen + commentLen;

        if (name.empty()) continue;
        bool isDir = name.back() == '/';

        // Zip-slip check: normalized destination must stay inside extractDir.
        fs::path dest = fs::weakly_canonical(base / name);
        std::string destStr = dest.string(), baseStr = base.string();
        if (destStr != baseStr && !startsWith(destStr, baseStr + "/")) {
            std::cout << "[X] Refusing unsafe zip entry: " << name << "\n";
            return false;
        }
        // Skip symlink entries (unix file type 0120000 in external attrs).
        uint32_t unixMode = extAttrs >> 16;
        if ((unixMode & 0170000) == 0120000) {
            std::cout << "[!] Skipping symlink zip entry: " << name << "\n";
            continue;
        }
        if (isDir) { fs::create_directories(dest, ec); continue; }

        // Local header -> data offset.
        size_t lp = localOffset;
        if (lp + 30 > z.size() || rd32(&z[lp]) != 0x04034b50) return false;
        uint16_t lNameLen = rd16(&z[lp + 26]);
        uint16_t lExtraLen = rd16(&z[lp + 28]);
        size_t dataOff = lp + 30 + lNameLen + lExtraLen;
        if (dataOff + compSize > z.size()) return false;

        std::vector<unsigned char> data;
        if (method == 0) {
            data.assign(z.begin() + dataOff, z.begin() + dataOff + compSize);
        } else if (method == 8) {
            if (!inflateRaw(&z[dataOff], compSize, data, uncompSize)) return false;
        } else {
            std::cout << "[X] Unsupported zip compression method " << method
                      << " for " << name << "\n";
            return false;
        }
        if (data.size() != uncompSize) return false;
        if (crc32(crc32(0, nullptr, 0), data.data(), (uInt)data.size()) != crc)
            return false;

        fs::create_directories(dest.parent_path(), ec);
        if (!writeFileBytes(dest.string(), data.data(), data.size())) return false;
        // Preserve unix permission bits when present (Java dropped them;
        // install chmods bin/ anyway). Default 0644.
        mode_t mode = unixMode ? (mode_t)(unixMode & 0777) : 0644;
        ::chmod(dest.c_str(), mode);
    }
    return true;
}

// ---------------------------------------------------------------- forward decls
static void install(const std::string& pkg);
static void returnPkg(const std::string& pkg);

// ---------------------------------------------------------------- help
static void help() {
    std::cout << "Usage:\n\npkg unpack [package] [Options] -- Installs package from local file [package].bpk.\n";
    std::cout << "pkg return [package] [Options] -- Removes package.\n\n";
    std::cout << "pkg scalp [Options] --essential \xE2\x80\x94 Downloads and upgrades packages, as well as the repository. (--essential upgrades and replaces essential packages)\n";
    std::cout << "pkg help -- Shows this screen.\n\n";
    std::cout << "\nVersion: " << VERSION << "\n";
    std::cout << "PLEASE NOTE: To install a local package, you must pass the --local flag.\n";
}

// ---------------------------------------------------------------- scalp / upgrade check
static void checkAndUpgrade(const std::string& pkg, const std::string& version) {
    std::string body;
    int status = httpGetRange("https://repo.beatos.org/" + pkg + ".bpk",
                              "bytes=0-64", body);
    if (status == 404)  // legacy .boxpkg fallback
        status = httpGetRange("https://repo.beatos.org/" + pkg + ".boxpkg",
                              "bytes=0-64", body);
    if (status == 0) {
        std::cout << "[!] Servers unaccessable? Error: wget failed\n";
        return;
    }
    if (status == 404) {
        std::cout << "[!] " << pkg << " not found in repository. Skipping...\n";
        return;
    }
    std::string firstLine = trim(body.substr(0, body.find('\n')));
    if (!startsWith(firstLine, "version=")) {
        std::cout << "[X] Corrupt or outdated package! The package should support \"pkg\" version 0.01 prerelease. Contact the creator of this package.\n";
        std::cout << "\nPackage: " << pkg << "\n";
        return;
    }
    std::string repoVersion = firstLine.substr(8);
    if (repoVersion != version) {
        std::cout << "[*] Upgrading " << pkg << " (" << version << " -> " << repoVersion << ")\n";
        returnPkg(pkg);
        install(pkg);
    }
}

static void scalp() {
    std::string packageList = P("/etc/pkg/.package_list");
    std::string trusted = P("/etc/pkg/trusted");
    std::error_code ec;
    if (!fs::exists(trusted)) {
        std::cout << "[!] Trusted keystore not found! Creating...\n";
        fs::create_directories(trusted, ec);
        if (ec || !httpDownload("https://repo.beatos.org/officialRepo.pub",
                                trusted + "/officialRepo.pub")) {
            std::cout << "[X] Failed to set up keystore: wget failed\n";
            return;
        }
        std::cout << "[*] Grabbed repo key.\n";
    }
    if (!fs::exists(packageList)) {
        std::cout << "[!] No packages to upgrade!\n";
        return;
    }
    std::error_code sec;
    auto sz = fs::file_size(packageList, sec);
    if (sec) {
        std::cout << "[!] Error reading package list! Your system is screwed unless you have a backup.\n";
        std::cout << "\n";
        std::cout << "P.S: lol get pwned noob\n";
        std::exit(1);  // Java: System.exit(0); nonzero here, documented.
    }
    if (sz == 0) {
        std::cout << "[!] No packages to upgrade!\n";
        return;
    }
    std::vector<std::string> lines;
    if (!readLines(packageList, lines)) {
        std::cout << "[X] Error reading package list: cannot open\n";
        std::cout << "\nlol ur system is screwed\n";
        std::cout << "unless u manually edit and fix /etc/pkg/.package_list\n";
        return;
    }
    std::string currentPkg, currentVer;
    bool havePkg = false, haveVer = false;
    for (auto& line : lines) {
        std::string t = trim(line);
        if (startsWith(t, "pkg=")) { currentPkg = t.substr(4); havePkg = true; }
        else if (startsWith(t, "ver=")) { currentVer = t.substr(4); haveVer = true; }
        else if (t == "}" && havePkg && haveVer) {
            checkAndUpgrade(currentPkg, currentVer);
            havePkg = haveVer = false;
            currentPkg.clear(); currentVer.clear();
        }
    }
}

// ---------------------------------------------------------------- registry
static void addPackageToRegistry(const std::string& pkgPath, const std::string& version) {
    std::string packageList = P("/etc/pkg/.package_list");
    std::ofstream out(packageList, std::ios::app);
    if (!out) {
        std::cout << "[X] Failed to update .package_list: cannot open\n";
        return;
    }
    std::string entry = "\npackage {\n\tpkg=" + pkgPath + "\n\tver=" + version + "\n}\n";
    out << entry;
    if (debugFlag) std::cout << "[*] Added package to /etc/pkg/.package_list\n";
}

static void removePackageFromRegistry(const std::string& pkgPath) {
    std::string packageList = P("/etc/pkg/.package_list");
    if (!fs::exists(packageList)) return;
    std::vector<std::string> lines;
    if (!readLines(packageList, lines)) {
        std::cout << "[X] Failed to update .package_list: cannot open\n";
        return;
    }
    std::vector<std::string> newLines, blockBuffer;
    bool skipBlock = false, insidePackage = false;
    for (auto& line : lines) {
        std::string t = trim(line);
        if (startsWith(t, "package {")) {
            insidePackage = true;
            skipBlock = false;
            blockBuffer.clear();
            blockBuffer.push_back(line);
            continue;
        }
        if (insidePackage) {
            blockBuffer.push_back(line);
            if (startsWith(t, "pkg=") && t.substr(4) == pkgPath) skipBlock = true;
            if (t == "}") {
                insidePackage = false;
                if (!skipBlock) newLines.insert(newLines.end(), blockBuffer.begin(), blockBuffer.end());
                blockBuffer.clear();
            }
        } else {
            newLines.push_back(line);
        }
    }
    newLines.erase(std::remove_if(newLines.begin(), newLines.end(),
                                  [](const std::string& l) { return trim(l).empty(); }),
                   newLines.end());
    std::ofstream out(packageList, std::ios::trunc);
    if (!out) {
        std::cout << "[X] Failed to update .package_list: cannot open\n";
        return;
    }
    for (auto& l : newLines) out << l << "\n";
    if (debugFlag) std::cout << "[*] Removed package from .package_list\n";
}

// ---------------------------------------------------------------- signature verification
// Java: loadPublicKey (PEM strip + X509EncodedKeySpec, RSA),
//       verifySignature (SHA256withRSA), verifyWithTrustStore (/etc/pkg/trusted/*.pub)
static EVP_PKEY* loadPublicKey(const std::string& path) {
    std::vector<unsigned char> bytes;
    if (!readFileBytes(path, bytes)) return nullptr;
    BIO* bio = BIO_new_mem_buf(bytes.data(), (int)bytes.size());
    EVP_PKEY* key = PEM_read_bio_PUBKEY(bio, nullptr, nullptr, nullptr);
    BIO_free(bio);
    if (key) return key;
    // Fallback: raw base64 DER, like the Java header-stripping path.
    std::string text(bytes.begin(), bytes.end());
    auto strip = [&](const std::string& s) {
        size_t pos;
        while ((pos = text.find(s)) != std::string::npos) text.erase(pos, s.size());
    };
    strip("-----BEGIN PUBLIC KEY-----");
    strip("-----END PUBLIC KEY-----");
    std::vector<unsigned char> der;
    if (!base64Decode(text, der)) return nullptr;
    const unsigned char* p = der.data();
    return d2i_PUBKEY(nullptr, &p, (long)der.size());
}

static bool verifySignature(const std::vector<unsigned char>& data,
                            const std::string& b64Signature, EVP_PKEY* key) {
    std::vector<unsigned char> sig;
    if (!base64Decode(b64Signature, sig)) return false;
    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    if (!ctx) return false;
    bool ok = EVP_DigestVerifyInit(ctx, nullptr, EVP_sha256(), nullptr, key) == 1 &&
              EVP_DigestVerifyUpdate(ctx, data.data(), data.size()) == 1 &&
              EVP_DigestVerifyFinal(ctx, sig.data(), sig.size()) == 1;
    EVP_MD_CTX_free(ctx);
    return ok;
}

static bool verifyWithTrustStore(const std::vector<unsigned char>& data,
                                 const std::string& signature) {
    std::string trustDir = P("/etc/pkg/trusted");
    if (!fs::exists(trustDir)) {
        std::cout << "[X] Trust store not found.\n";
        return false;
    }
    std::vector<fs::path> keys;
    std::error_code ec;
    for (auto& e : fs::directory_iterator(trustDir, ec)) {
        if (e.path().extension() == ".pub") keys.push_back(e.path());
    }
    std::sort(keys.begin(), keys.end());
    for (auto& keyPath : keys) {
        EVP_PKEY* key = loadPublicKey(keyPath.string());
        if (!key) continue;
        bool ok = verifySignature(data, signature, key);
        EVP_PKEY_free(key);
        if (ok) {
            if (debugFlag)
                std::cout << "[*] Verified with key: " << keyPath.filename().string() << "\n";
            return true;
        }
    }
    return false;
}

// ---------------------------------------------------------------- hooks
static void runHook(const std::string& hookPath) {
    std::vector<std::string> lines;
    if (!readLines(hookPath, lines)) {
        std::cout << "[X] Hook exec failed: cannot open\n";
        return;
    }
    std::string lang, script;
    bool haveLang = false, haveScript = false, knownLanguage = false;
    for (auto& raw : lines) {
        std::string line = trim(raw);
        if (startsWith(line, "lang=")) { lang = trim(line.substr(5)); haveLang = true; }
        if (startsWith(line, "script=(") && endsWith(line, ")")) {
            script = line.substr(8, line.size() - 1 - 8);
            haveScript = true;
        }
    }
    if (!haveLang || !haveScript) {
        std::cout << "[X] Invalid hook format.\n";
        return;
    }
    if (toLower(lang) == "shell") {
        knownLanguage = true;
        runProcess({"/bin/sh", "-c", script});
    }
    if (!knownLanguage) std::cout << "[X] Hook language unknown.\n";
}

// ---------------------------------------------------------------- return (remove)
static void returnPkg(const std::string& pkg) {
    std::string pkgRoot = P("/etc/pkg/" + pkg);
    if (!fs::exists(pkgRoot)) {
        std::cout << "[X] Package \"" << pkg << "\" is not installed.\n";
        return;
    }
    const char* dirs[3] = {"bin", "lib", "lib64"};
    for (int i = 0; i < 3; i++) {
        std::string sourceDir = pkgRoot + "/" + dirs[i];
        std::string targetDir = P(std::string("/") + dirs[i]);
        if (!fs::exists(sourceDir)) continue;
        std::error_code ec;
        for (auto& child : fs::directory_iterator(sourceDir, ec)) {
            std::string link = targetDir + "/" + child.path().filename().string();
            std::error_code lec;
            if (fs::is_symlink(link, lec)) {
                if (!fs::remove(link, lec))
                    std::cout << "[X] Failed to remove symlink " << link << ": " << lec.message() << "\n";
                else if (debugFlag)
                    std::cout << "[*] Removed symlink: " << link << "\n";
            }
        }
        if (ec) std::cout << "[X] Error reading " << sourceDir << ": " << ec.message() << "\n";
    }
    std::error_code ec;
    fs::remove_all(pkgRoot, ec);  // Java: rm -rf
    if (ec) {
        std::cout << "[X] Failed to delete package directory: " << ec.message() << "\n";
        return;
    }
    if (debugFlag) std::cout << "[*] Deleted " << pkgRoot << "\n";
    removePackageFromRegistry(pkg);
    std::cout << "[!] Package \"" << pkg << "\" removed.\n";
}

// ---------------------------------------------------------------- install
static void install(const std::string& pkg) {
    std::string tmpDir = P("/tmp");
    std::error_code ec;
    fs::create_directories(tmpDir, ec);

    if (localInstall) {
        std::cout << "Attempting to install local package \"" << pkg << "\"...\n";

        // Extension check: .bpk is current; .boxpkg kept as legacy fallback.
        std::string fileName = fs::path(pkg).filename().string();
        if (!endsWith(fileName, ".bpk") && !endsWith(fileName, ".boxpkg")) {
            std::cout << "[X] Does not have .bpk extension!\nExiting...\n\n\n";
            std::exit(1);  // Java: exit(0); nonzero here, documented.
        }
        std::vector<std::string> lines;
        if (!readLines(pkg, lines)) {
            std::cout << "Error Message: cannot open " << pkg << "\n";
            std::cout << "Failed to install package \"" << pkg << "\"...\n";
            std::exit(1);
        }
        std::string name, description, version, b64zip, signature;
        bool haveName = false, haveDesc = false, haveB64 = false, haveSig = false;
        for (auto& raw : lines) {
            std::string line = trim(raw);
            if (line.empty() || line.find('=') == std::string::npos) continue;
            size_t eq = line.find('=');
            std::string key = trim(line.substr(0, eq));
            std::string value = trim(line.substr(eq + 1));
            if (key == "name") { name = value; haveName = true; }
            else if (key == "description") { description = value; haveDesc = true; }
            else if (key == "version") { version = value; }
            else if (key == "b64") { b64zip = value; haveB64 = true; }
            else if (key == "signature") { signature = value; haveSig = true; }
            if (debugFlag) std::cout << line << "\n";
        }
        if (!haveName || !haveDesc || !haveB64 || !haveSig) {
            std::cout << "[X] \"" << pkg << "\" is corrupted! Contact the author of this file.\n";
            std::exit(1);
        }

        std::cout << "--Package info--\nName: " << name << "\n";
        std::cout << "Description: " << description << "\n";
        if (fs::exists(P("/etc/pkg/" + name))) {
            std::cout << "[X] Pacakge \"" << name << "\" is already installed. Use \"pkg scalp\" to check for the latest version.\n";
            return;
        }

        std::string outFile = tmpDir + "/" + name + ".zip";
        std::string extractDir = tmpDir + "/" + name;

        std::vector<unsigned char> zipData;
        if (!base64Decode(b64zip, zipData)) {
            std::cout << "[X] \"" << pkg << "\" is corrupted! Contact the author of this file.\n";
            std::exit(1);
        }
        if (!verifyWithTrustStore(zipData, signature)) {
            std::cout << "[X] Could not verify signature! Cancelling..\n";
            std::exit(1);  // Java: exit(1) here. Preserved.
        }
        std::cout << "[!] Package verified!\n";
        if (!writeFileBytes(outFile, zipData.data(), zipData.size())) {
            std::cout << "Error Message: cannot write " << outFile << "\n";
            std::exit(1);
        }
        if (debugFlag) std::cout << "Stored " << name << ".zip successfully to tmp/ directory.\n";

        fs::create_directories(extractDir, ec);
        if (!unzip(outFile, extractDir)) {
            std::cout << "Error Message: failed to unzip " << outFile << "\n";
            std::cout << "Failed to install package \"" << pkg << "\"...\n";
            std::exit(1);
        }
        if (debugFlag) std::cout << "Unpacked .zip to " << extractDir << "\n";

        std::string pkgInfoPath = extractDir + "/.packageInfo";
        if (!fs::exists(pkgInfoPath)) {
            std::cout << "[X] Installation data not in package!\n";
            if (debugFlag) {
                std::cout << "Directory: " << extractDir << "\n";
                std::cout << "[X] FILE MISSING: .packageInfo\n";
            }
            std::exit(1);
        }

        std::cout << "[*] Installing...\n";
        std::string exec, extraHook;
        std::vector<std::string> infoLines;
        readLines(pkgInfoPath, infoLines);
        for (auto& raw : infoLines) {
            std::string line = trim(raw);
            if (line.empty() || line.find('=') == std::string::npos) continue;
            size_t eq = line.find('=');
            std::string key = trim(line.substr(0, eq));
            std::string value = trim(line.substr(eq + 1));
            if (key == "exec") exec = value;
            else if (key == "installHook") extraHook = value;
            // lib= is only for the package builder
        }

        if (exec.empty()) {
            std::cout << "[X] Package data incomplete/corrupted! Cannot install package! Returning...\n";
            std::exit(1);
        }

        std::string pkgInstalls = P("/etc/pkg/" + name);
        fs::create_directories(pkgInstalls, ec);
        // Java: cp -aL extractDir/. /etc/pkg/<name>/
        {
            std::error_code cec;
            for (auto it = fs::recursive_directory_iterator(
                     extractDir, fs::directory_options::follow_directory_symlink, cec);
                 !cec && it != fs::recursive_directory_iterator(); it.increment(cec)) {
                fs::path rel = fs::relative(it->path(), extractDir, cec);
                fs::path dest = fs::path(pkgInstalls) / rel;
                if (it->is_directory(cec)) {
                    fs::create_directories(dest, cec);
                } else if (it->is_regular_file(cec)) {
                    fs::create_directories(dest.parent_path(), cec);
                    fs::copy_file(it->path(), dest,
                                  fs::copy_options::overwrite_existing, cec);
                    std::error_code pec;
                    auto perms = fs::status(it->path(), pec).permissions();
                    if (!pec) fs::permissions(dest, perms, pec);
                }
            }
            if (cec) {
                std::cout << "[X] ERROR! " << cec.message() << "\n";
                std::exit(1);
            }
        }
        if (debugFlag)
            std::cout << "[*] Making all files in /etc/pkg/" << name << "/bin/ executable...\n";
        // Java: chmod -R +x /etc/pkg/<name>/bin/
        {
            std::string binDir = pkgInstalls + "/bin";
            if (fs::exists(binDir)) {
                std::error_code cec;
                for (auto it = fs::recursive_directory_iterator(binDir, cec);
                     !cec && it != fs::recursive_directory_iterator(); it.increment(cec)) {
                    std::error_code pec;
                    auto perms = fs::status(it->path(), pec).permissions();
                    if (!pec)
                        fs::permissions(it->path(),
                                        perms | fs::perms::owner_exec |
                                            fs::perms::group_exec | fs::perms::others_exec,
                                        pec);
                }
            }
        }

        if (debugFlag) std::cout << "[*] Creating symlinks...\n";
        const char* dirs[3] = {"bin", "lib", "lib64"};
        for (int i = 0; i < 3; i++) {
            std::string sourceDir = pkgInstalls + "/" + dirs[i];
            std::string targetDir = P(std::string("/") + dirs[i]);
            if (!fs::exists(sourceDir)) continue;
            fs::create_directories(targetDir, ec);
            std::error_code dec;
            for (auto& child : fs::directory_iterator(sourceDir, dec)) {
                std::string link = targetDir + "/" + child.path().filename().string();
                std::error_code lec;
                if (!fs::exists(link)) {  // follows symlinks, like Java Files.exists
                    fs::create_symlink(fs::absolute(child.path()), link, lec);
                    if (lec)
                        std::cout << "[X] Failed symlink " << child.path().string()
                                  << ": " << lec.message() << "\n";
                    else if (debugFlag)
                        std::cout << "[*] Symlinked " << child.path().string()
                                  << " -> " << link << "\n";
                } else if (debugFlag) {
                    std::cout << "[!] Skipped existing: " << link << "\n";
                }
            }
            if (dec)
                std::cout << "[X] Error reading directory " << sourceDir
                          << ": " << dec.message() << "\n";
        }

        std::string pkgData = P("/var/pkg/" + name);
        fs::create_directories(pkgData, ec);
        std::string dataSym = pkgInstalls + "/data";
        {
            std::error_code lec;
            fs::create_symlink(pkgData, dataSym, lec);
            if (lec) {
                std::cout << "Error Message: " << lec.message() << "\n";
                std::cout << "Failed to install package \"" << pkg << "\"\n";
                std::exit(1);
            }
        }

        if (!extraHook.empty()) {
            fs::path hookPath = fs::weakly_canonical(fs::path(extractDir) / extraHook);
            if (fs::exists(hookPath)) {
                if (debugFlag) std::cout << "[*] Running hook(s)...\n";
                runHook(hookPath.string());
            } else {
                std::cout << "[X] Hook not found: " << hookPath.string() << "\n";
            }
        }

        std::cout << "[!] Package Installed!\n";
        {
            std::error_code rec;
            fs::remove_all(extractDir, rec);
            fs::remove(outFile, rec);
            if (rec) std::cout << "[!] Failed to clean /tmp:" << rec.message() << "\n";
        }
        addPackageToRegistry(name, version);
    } else {
        std::cout << "Attempting to install global package \"" << pkg << "\"...\n";
        std::string downloadUrl = "https://repo.beatos.org/" + pkg + ".bpk";
        int headStatus = httpHead(downloadUrl);
        if (headStatus == 404) {
            // Legacy fallback: older repo packages use .boxpkg.
            downloadUrl = "https://repo.beatos.org/" + pkg + ".boxpkg";
            headStatus = httpHead(downloadUrl);
        }
        if (headStatus == 404) {
            std::cout << "[X] Package \"" << pkg << "\" not found in beat!os repository.\n";
            return;
        }
        if (headStatus == 0) {
            std::cout << "[X] Failed to fetch package: wget failed\n";
            return;
        }
        std::cout << "[*] Downloading " << pkg << "...\n";
        std::string tmpPkg = tmpDir + "/" + pkg + ".bpk";
        if (!httpDownload(downloadUrl, tmpPkg)) {
            std::cout << "[X] Failed to fetch package: wget failed\n";
            return;
        }
        localInstall = true;
        install(tmpPkg);
        localInstall = false;
        std::error_code rec;
        fs::remove(tmpPkg, rec);
    }
}

// ---------------------------------------------------------------- main
int main(int argc, char** argv) {
    std::string command, packageName;
    bool haveCommand = false, havePackage = false;

    if (argc < 2) { help(); return 0; }

    for (int i = 1; i < argc; i++) {
        std::string arg = argv[i];
        if (arg == "--local") localInstall = true;
        else if (arg == "--debug") debugFlag = true;
        else if (!haveCommand) { command = arg; haveCommand = true; }
        else if (!havePackage) { packageName = arg; havePackage = true; }
    }
    if (debugFlag)
        std::cout << "Command: " << command << "\nPackage: " << packageName << "\n";

    if (command == "unpack") {
        if (!havePackage) { help(); return 0; }
        install(packageName);
    } else if (command == "help") {
        help();
        return 0;
    } else if (command == "return") {
        if (!havePackage) { help(); return 0; }
        returnPkg(packageName);
    } else if (command == "scalp") {
        scalp();
    } else {
        help();
    }
    return 0;
}
