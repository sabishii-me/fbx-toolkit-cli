#include "command.h"
#include <fbxsdk.h>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

// Blendshape animation for engines (written for AKA Facehub's take export).
//
// blendshape-targets <model.fbx>
//   Prints the model's top nodes and every mesh node with blendshape channels:
//   {"topNodes":["Body","Armature"],
//    "meshes":[{"path":"Body/Face","channels":["Smile", ...]}]}
//   Paths are full node paths from the scene root; channel names are what Unity
//   and three.js name the blendshapes.
//
// blendshape-anim <input.json> <output.fbx>
//   {"take":"T","startTimecode":"01:00:00:00","fps":24,"frames":100,
//    "topNodes":["Body","Armature"],
//    "meshes":[{"path":"Body/Face",
//               "channels":[{"name":"A","keys":[[0,0.0],[12,100.0]]}]}]}
//   Writes the node hierarchy (every top node, and every node down to each
//   mesh node), on each mesh node a placeholder mesh (one triangle) with a
//   BlendShape deformer: one channel per name with a zero-delta target shape,
//   and DeformPercent curves (0-100) with linear keys at the given frames.
//   Time starts at 0; the start timecode goes into the scene info. Unity binds
//   the clip by node path and channel name, so it plays on the real model.

namespace blendshape_anim {

// ------------------------------------------------------------- tiny JSON

struct Json {
    enum Type { Null, Bool, Number, String, Array, Object } type = Null;
    bool b = false;
    double n = 0;
    std::string s;
    std::vector<Json> a;
    std::vector<std::pair<std::string, Json>> o;

    const Json& operator[](const std::string& key) const {
        static const Json none;
        for (const auto& kv : o) if (kv.first == key) return kv.second;
        return none;
    }
};

class Parser {
    const std::string& t;
    size_t i = 0;

    void Ws() { while (i < t.size() && (t[i] == ' ' || t[i] == '\n' || t[i] == '\r' || t[i] == '\t')) i++; }
    [[noreturn]] void Fail(const char* what) {
        std::ostringstream e;
        e << "JSON: " << what << " at " << i;
        throw std::runtime_error(e.str());
    }
    static void Utf8(std::string& out, uint32_t c) {
        if (c < 0x80) out += char(c);
        else if (c < 0x800) { out += char(0xC0 | (c >> 6)); out += char(0x80 | (c & 0x3F)); }
        else if (c < 0x10000) { out += char(0xE0 | (c >> 12)); out += char(0x80 | ((c >> 6) & 0x3F)); out += char(0x80 | (c & 0x3F)); }
        else { out += char(0xF0 | (c >> 18)); out += char(0x80 | ((c >> 12) & 0x3F)); out += char(0x80 | ((c >> 6) & 0x3F)); out += char(0x80 | (c & 0x3F)); }
    }
    uint32_t Hex4() {
        if (i + 4 > t.size()) Fail("short \\u escape");
        uint32_t v = 0;
        for (int k = 0; k < 4; k++) {
            char c = t[i++];
            v <<= 4;
            if (c >= '0' && c <= '9') v |= c - '0';
            else if (c >= 'a' && c <= 'f') v |= c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') v |= c - 'A' + 10;
            else Fail("bad \\u escape");
        }
        return v;
    }
    std::string Str() {
        if (t[i] != '"') Fail("expected string");
        i++;
        std::string out;
        while (i < t.size() && t[i] != '"') {
            char c = t[i++];
            if (c != '\\') { out += c; continue; }
            if (i >= t.size()) Fail("bad escape");
            char e = t[i++];
            switch (e) {
                case '"': out += '"'; break;
                case '\\': out += '\\'; break;
                case '/': out += '/'; break;
                case 'b': out += '\b'; break;
                case 'f': out += '\f'; break;
                case 'n': out += '\n'; break;
                case 'r': out += '\r'; break;
                case 't': out += '\t'; break;
                case 'u': {
                    uint32_t c1 = Hex4();
                    if (c1 >= 0xD800 && c1 < 0xDC00 && i + 1 < t.size() && t[i] == '\\' && t[i + 1] == 'u') {
                        i += 2;
                        uint32_t c2 = Hex4();
                        c1 = 0x10000 + ((c1 - 0xD800) << 10) + (c2 - 0xDC00);
                    }
                    Utf8(out, c1);
                    break;
                }
                default: Fail("bad escape");
            }
        }
        if (i >= t.size()) Fail("unterminated string");
        i++;
        return out;
    }

public:
    explicit Parser(const std::string& text) : t(text) {}

    Json Value() {
        Ws();
        if (i >= t.size()) Fail("unexpected end");
        Json v;
        char c = t[i];
        if (c == '{') {
            v.type = Json::Object;
            i++;
            Ws();
            if (t[i] == '}') { i++; return v; }
            while (true) {
                Ws();
                std::string k = Str();
                Ws();
                if (t[i++] != ':') Fail("expected ':'");
                v.o.emplace_back(k, Value());
                Ws();
                if (t[i] == ',') { i++; continue; }
                if (t[i] == '}') { i++; return v; }
                Fail("expected ',' or '}'");
            }
        }
        if (c == '[') {
            v.type = Json::Array;
            i++;
            Ws();
            if (t[i] == ']') { i++; return v; }
            while (true) {
                v.a.push_back(Value());
                Ws();
                if (t[i] == ',') { i++; continue; }
                if (t[i] == ']') { i++; return v; }
                Fail("expected ',' or ']'");
            }
        }
        if (c == '"') { v.type = Json::String; v.s = Str(); return v; }
        if (t.compare(i, 4, "true") == 0) { i += 4; v.type = Json::Bool; v.b = true; return v; }
        if (t.compare(i, 5, "false") == 0) { i += 5; v.type = Json::Bool; return v; }
        if (t.compare(i, 4, "null") == 0) { i += 4; return v; }
        size_t start = i;
        while (i < t.size() && (isdigit((unsigned char)t[i]) || t[i] == '-' || t[i] == '+' || t[i] == '.' || t[i] == 'e' || t[i] == 'E')) i++;
        if (start == i) Fail("unexpected character");
        v.type = Json::Number;
        v.n = std::stod(t.substr(start, i - start));
        return v;
    }
};

static std::string Escape(const std::string& text) {
    std::string out;
    for (unsigned char c : text) {
        if (c == '"' || c == '\\') { out += '\\'; out += char(c); }
        else if (c < 0x20) {
            char buf[8];
            snprintf(buf, sizeof buf, "\\u%04x", c);
            out += buf;
        } else out += char(c);
    }
    return out;
}

// ------------------------------------------------------------- targets

class TargetsCommand : public Command {
    static void Walk(FbxNode* node, const std::string& path, std::ostringstream& out, bool& first) {
        FbxMesh* mesh = node->GetMesh();
        if (mesh) {
            std::vector<std::string> channels;
            int deformers = mesh->GetDeformerCount(FbxDeformer::eBlendShape);
            for (int d = 0; d < deformers; d++) {
                auto* bs = static_cast<FbxBlendShape*>(mesh->GetDeformer(d, FbxDeformer::eBlendShape));
                for (int c = 0; c < bs->GetBlendShapeChannelCount(); c++)
                    channels.push_back(bs->GetBlendShapeChannel(c)->GetName());
            }
            if (!channels.empty()) {
                out << (first ? "" : ",") << "{\"path\":\"" << Escape(path) << "\",\"channels\":[";
                for (size_t c = 0; c < channels.size(); c++) out << (c ? "," : "") << "\"" << Escape(channels[c]) << "\"";
                out << "]}";
                first = false;
            }
        }
        for (int i = 0; i < node->GetChildCount(); i++) {
            FbxNode* child = node->GetChild(i);
            Walk(child, path + "/" + child->GetName(), out, first);
        }
    }

public:
    const char* GetName() const override { return "blendshape-targets"; }
    const char* GetDescription() const override {
        return "List the top nodes and every mesh node with blendshape channels (node path, channel names) as JSON";
    }
    const char* GetUsage() const override { return "blendshape-targets <model.fbx>"; }

    int Execute(const std::vector<std::string>& args) override {
        if (args.size() != 1) {
            std::cerr << "Usage: tools " << GetUsage() << "\n";
            return 1;
        }
        FbxManager* manager = FbxManager::Create();
        FbxIOSettings* io = FbxIOSettings::Create(manager, IOSROOT);
        manager->SetIOSettings(io);
        io->SetBoolProp(IMP_FBX_ANIMATION, false);
        io->SetBoolProp(IMP_FBX_EXTRACT_EMBEDDED_DATA, false);
        FbxImporter* importer = FbxImporter::Create(manager, "");
        if (!importer->Initialize(args[0].c_str(), -1, io)) {
            std::cerr << "Error loading file: " << importer->GetStatus().GetErrorString() << "\n";
            manager->Destroy();
            return 1;
        }
        FbxScene* scene = FbxScene::Create(manager, "scene");
        if (!importer->Import(scene)) {
            std::cerr << "Error importing file: " << importer->GetStatus().GetErrorString() << "\n";
            manager->Destroy();
            return 1;
        }
        importer->Destroy();
        FbxNode* root = scene->GetRootNode();
        std::ostringstream out;
        out << "{\"topNodes\":[";
        for (int i = 0; i < root->GetChildCount(); i++)
            out << (i ? "," : "") << "\"" << Escape(root->GetChild(i)->GetName()) << "\"";
        out << "],\"meshes\":[";
        bool first = true;
        for (int i = 0; i < root->GetChildCount(); i++) Walk(root->GetChild(i), root->GetChild(i)->GetName(), out, first);
        out << "]}\n";
        manager->Destroy();
        std::cout << out.str();
        return 0;
    }
};

// ------------------------------------------------------------- anim

class AnimCommand : public Command {
    static FbxTime::EMode TimeMode(double fps) {
        for (double precision = 1e-6; precision < 1e3; precision *= 10) {
            FbxTime::EMode m = FbxTime::ConvertFrameRateToTimeMode(fps, precision);
            if (m != FbxTime::eCustom && std::fabs(FbxTime::GetFrameRate(m) - fps) < 1e-3) return m;
        }
        return FbxTime::eCustom;
    }

    static FbxTime At(double frame, double fps) {
        FbxTime t;
        t.SetSecondDouble(frame / fps);
        return t;
    }

    static FbxNode* Node(FbxScene* scene, std::map<std::string, FbxNode*>& nodes, const std::string& path) {
        auto it = nodes.find(path);
        if (it != nodes.end()) return it->second;
        size_t cut = path.rfind('/');
        FbxNode* parent = cut == std::string::npos ? scene->GetRootNode() : Node(scene, nodes, path.substr(0, cut));
        FbxNode* node = FbxNode::Create(scene, (cut == std::string::npos ? path : path.substr(cut + 1)).c_str());
        parent->AddChild(node);
        nodes[path] = node;
        return node;
    }

public:
    const char* GetName() const override { return "blendshape-anim"; }
    const char* GetDescription() const override {
        return "Write blendshape (DeformPercent) animation from JSON, on placeholder meshes at the model's node paths";
    }
    const char* GetUsage() const override { return "blendshape-anim <input.json> <output.fbx>"; }

    int Execute(const std::vector<std::string>& args) override {
        if (args.size() != 2) {
            std::cerr << "Usage: tools " << GetUsage() << "\n";
            return 1;
        }
        Json in;
        try {
            std::ifstream f(args[0], std::ios::binary);
            if (!f) throw std::runtime_error("cannot read " + args[0]);
            std::stringstream text;
            text << f.rdbuf();
            const std::string s = text.str();
            in = Parser(s).Value();
        } catch (const std::exception& e) {
            std::cerr << "Error: " << e.what() << "\n";
            return 1;
        }
        const double fps = in["fps"].n;
        const int frames = (int)in["frames"].n;
        if (!(fps > 0) || frames < 1) {
            std::cerr << "Error: fps and frames must be positive\n";
            return 1;
        }

        FbxManager* manager = FbxManager::Create();
        FbxIOSettings* io = FbxIOSettings::Create(manager, IOSROOT);
        manager->SetIOSettings(io);
        FbxScene* scene = FbxScene::Create(manager, "scene");

        FbxTime::EMode mode = TimeMode(fps);
        scene->GetGlobalSettings().SetTimeMode(mode);
        if (mode == FbxTime::eCustom) scene->GetGlobalSettings().SetCustomFrameRate(fps);
        FbxTimeSpan span(At(0, fps), At(frames - 1, fps));
        scene->GetGlobalSettings().SetTimelineDefaultTimeSpan(span);

        FbxDocumentInfo* info = FbxDocumentInfo::Create(manager, "SceneInfo");
        info->mTitle = in["take"].s.c_str();
        info->mComment = ("start timecode " + in["startTimecode"].s).c_str();
        scene->SetSceneInfo(info);

        const std::string take = in["take"].s.empty() ? "Take" : in["take"].s;
        FbxAnimStack* stack = FbxAnimStack::Create(scene, take.c_str());
        FbxAnimLayer* layer = FbxAnimLayer::Create(scene, "Base Layer");
        stack->AddMember(layer);
        stack->SetLocalTimeSpan(span);
        stack->SetReferenceTimeSpan(span);
        scene->SetCurrentAnimationStack(stack);

        std::map<std::string, FbxNode*> nodes;
        for (const Json& top : in["topNodes"].a) Node(scene, nodes, top.s);

        int channels = 0, keys = 0;
        for (const Json& m : in["meshes"].a) {
            FbxNode* node = Node(scene, nodes, m["path"].s);
            FbxMesh* mesh = FbxMesh::Create(scene, (std::string(node->GetName()) + "_placeholder").c_str());
            mesh->InitControlPoints(3);
            const FbxVector4 points[3] = {FbxVector4(0, 0, 0), FbxVector4(0.1, 0, 0), FbxVector4(0, 0.1, 0)};
            for (int p = 0; p < 3; p++) mesh->SetControlPointAt(points[p], p);
            mesh->BeginPolygon();
            for (int p = 0; p < 3; p++) mesh->AddPolygon(p);
            mesh->EndPolygon();
            node->SetNodeAttribute(mesh);
            FbxBlendShape* bs = FbxBlendShape::Create(scene, (std::string(node->GetName()) + "_BlendShape").c_str());
            mesh->AddDeformer(bs);
            for (const Json& c : m["channels"].a) {
                FbxBlendShapeChannel* ch = FbxBlendShapeChannel::Create(scene, c["name"].s.c_str());
                bs->AddBlendShapeChannel(ch);
                FbxShape* shape = FbxShape::Create(scene, c["name"].s.c_str());
                shape->InitControlPoints(3);
                for (int p = 0; p < 3; p++) shape->SetControlPointAt(points[p], p);
                ch->AddTargetShape(shape, 100);
                FbxAnimCurve* curve = ch->DeformPercent.GetCurve(layer, true);
                curve->KeyModifyBegin();
                for (const Json& k : c["keys"].a) {
                    if (k.a.size() < 2) continue;
                    FbxTime t = At(k.a[0].n, fps);
                    int idx = curve->KeyAdd(t);
                    curve->KeySet(idx, t, (float)k.a[1].n, FbxAnimCurveDef::eInterpolationLinear);
                    keys++;
                }
                curve->KeyModifyEnd();
                channels++;
            }
        }

        FbxExporter* exporter = FbxExporter::Create(manager, "");
        const int binary = manager->GetIOPluginRegistry()->GetNativeWriterFormat();
        if (!exporter->Initialize(args[1].c_str(), binary, io) || !exporter->Export(scene)) {
            std::cerr << "Error writing output: " << exporter->GetStatus().GetErrorString() << "\n";
            manager->Destroy();
            return 1;
        }
        manager->Destroy();
        std::cout << "{\"output\":\"" << Escape(args[1]) << "\",\"meshes\":" << in["meshes"].a.size()
                  << ",\"channels\":" << channels << ",\"keys\":" << keys << ",\"fps\":" << fps
                  << ",\"frames\":" << frames << "}\n";
        return 0;
    }
};

}  // namespace blendshape_anim
