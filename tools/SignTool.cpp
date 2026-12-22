#include "CryptoVerify.hpp"
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace {

using namespace hksr::modhost;

bool ReadAllBytes(const std::filesystem::path& p, std::vector<std::uint8_t>& out) {
    std::ifstream f(p, std::ios::binary | std::ios::ate);
    if (!f)
        return false;
    const auto sz = static_cast<std::size_t>(f.tellg());
    out.resize(sz);
    f.seekg(0, std::ios::beg);
    if (sz > 0)
        f.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(sz));
    return f.good() || f.eof();
}

bool WriteText(const std::filesystem::path& p, const std::string& text) {
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    if (!f)
        return false;
    f.write(text.data(), static_cast<std::streamsize>(text.size()));
    return f.good();
}

void PrintUsage() {
    std::cerr << "Usage:\n"
              << "  HksrSignTool keygen <private_seed_out.key> <public_out.pub>\n"
              << "  HksrSignTool sign   <file> <private_seed.key> <sig_out.sig>\n"
              << "  HksrSignTool verify <file> <public.pub> <sig.sig>\n"
              << "  HksrSignTool sha256 <file>\n";
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 3) {
        PrintUsage();
        return 2;
    }
    const std::string cmd = argv[1];

    if (cmd == "keygen" && argc == 4) {
        Ed25519Seed seed{};
        if (!GenerateRandomSeed(seed)) {
            std::cerr << "BCryptGenRandom failed\n";
            return 1;
        }
        Ed25519SecretKey sk{};
        Ed25519PublicKey pk{};
        Ed25519KeypairFromSeed(seed, sk, pk);
        if (!WriteText(argv[2], BytesToHex(seed.data(), seed.size()) + "\n") ||
            !WriteText(argv[3], BytesToHex(pk.data(), pk.size()) + "\n")) {
            std::cerr << "Failed writing key files\n";
            return 1;
        }
        std::cout << "Generated Ed25519 keypair. Public key:\n" << BytesToHex(pk.data(), pk.size()) << "\n";
        return 0;
    }

    if (cmd == "sign" && argc == 5) {
        std::vector<std::uint8_t> msg;
        std::vector<std::uint8_t> seed_text;
        if (!ReadAllBytes(argv[2], msg) || !ReadAllBytes(argv[3], seed_text)) {
            std::cerr << "Failed reading input or key file\n";
            return 1;
        }
        Ed25519Seed seed{};
        const std::string_view sv(reinterpret_cast<const char*>(seed_text.data()), seed_text.size());
        if (!HexToBytes(sv, seed.data(), seed.size())) {
            std::cerr << "Invalid 32-byte hex private seed\n";
            return 1;
        }
        Ed25519SecretKey sk{};
        Ed25519PublicKey pk{};
        Ed25519KeypairFromSeed(seed, sk, pk);
        Ed25519Signature sig{};
        Ed25519Sign(sk, msg.data(), msg.size(), sig);
        if (!WriteText(argv[4], BytesToHex(sig.data(), sig.size()) + "\n")) {
            std::cerr << "Failed writing signature file\n";
            return 1;
        }
        std::cout << "Signed " << argv[2] << " -> " << argv[4] << "\n";
        return 0;
    }

    if (cmd == "verify" && argc == 5) {
        std::vector<std::uint8_t> msg, pub_text, sig_text;
        if (!ReadAllBytes(argv[2], msg) || !ReadAllBytes(argv[3], pub_text) || !ReadAllBytes(argv[4], sig_text)) {
            std::cerr << "Failed reading input/key/sig files\n";
            return 1;
        }
        Ed25519PublicKey pk{};
        Ed25519Signature sig{};
        if (!HexToBytes(std::string_view(reinterpret_cast<const char*>(pub_text.data()), pub_text.size()), pk.data(),
                        pk.size()) ||
            !ParseEd25519Signature(std::string_view(reinterpret_cast<const char*>(sig_text.data()), sig_text.size()),
                                   sig)) {
            std::cerr << "Invalid public key or signature format\n";
            return 1;
        }
        if (!Ed25519Verify(pk, msg.data(), msg.size(), sig)) {
            std::cerr << "INVALID signature\n";
            return 1;
        }
        std::cout << "Signature VALID\n";
        return 0;
    }

    if (cmd == "sha256" && argc == 3) {
        Sha256Digest digest{};
        std::string err;
        if (!ComputeFileSha256(argv[2], digest, &err)) {
            std::cerr << err << "\n";
            return 1;
        }
        std::cout << BytesToHex(digest.data(), digest.size()) << "\n";
        return 0;
    }

    PrintUsage();
    return 2;
}
