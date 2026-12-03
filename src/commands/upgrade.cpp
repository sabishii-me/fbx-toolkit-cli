#include "command.h"
#include <fbxsdk.h>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

// Rewrite an FBX file in the SDK's current binary format.
//
// Readers outside the FBX SDK (three.js, Blender, Assimp) only read FBX 7.x. Files from older
// exporters (FBX 6.x, e.g. FileVersion 6100) and ASCII files are opened by the SDK, which converts
// the scene on import, and written back out unchanged in content: the same nodes, meshes, materials,
// texture references and animation, in the native binary format of this SDK.
class UpgradeCommand : public Command {
private:
    static std::string Version(int major, int minor, int revision) {
        std::ostringstream out;
        out << major << "." << minor << "." << revision;
        return out.str();
    }

    static std::string Escape(const std::string& text) {
        std::string out;
        for (char c : text) {
            if (c == '"' || c == '\\') { out += '\\'; out += c; }
            else if (c == '\n') out += "\\n";
            else out += c;
        }
        return out;
    }

public:
    const char* GetName() const override { return "upgrade"; }
    const char* GetDescription() const override {
        return "Rewrite an FBX file (any version, binary or ASCII) in the SDK's current binary FBX format";
    }
    const char* GetUsage() const override { return "upgrade <input.fbx> <output.fbx>"; }

    int Execute(const std::vector<std::string>& args) override {
        if (args.size() != 2) {
            std::cerr << "Usage: tools " << GetUsage() << "\n";
            return 1;
        }
        const std::string inputPath = args[0];
        const std::string outputPath = args[1];
        if (inputPath == outputPath) {
            std::cerr << "Error: input and output paths must differ.\n";
            return 1;
        }

        FbxManager* manager = FbxManager::Create();
        if (!manager) {
            std::cerr << "Error: unable to create FBX manager.\n";
            return 1;
        }
        FbxIOSettings* io = FbxIOSettings::Create(manager, IOSROOT);
        manager->SetIOSettings(io);

        FbxImporter* importer = FbxImporter::Create(manager, "");
        if (!importer->Initialize(inputPath.c_str(), -1, io)) {
            std::cerr << "Error loading file: " << importer->GetStatus().GetErrorString() << "\n";
            importer->Destroy();
            manager->Destroy();
            return 1;
        }
        int major = 0, minor = 0, revision = 0;
        importer->GetFileVersion(major, minor, revision);
        const std::string inputVersion = Version(major, minor, revision);

        FbxScene* scene = FbxScene::Create(manager, "scene");
        if (!importer->Import(scene)) {
            std::cerr << "Error importing file: " << importer->GetStatus().GetErrorString() << "\n";
            importer->Destroy();
            manager->Destroy();
            return 1;
        }
        importer->Destroy();

        // Keep textures as references, as they were; nothing is embedded that was not.
        io->SetBoolProp(EXP_FBX_EMBEDDED, false);

        FbxExporter* exporter = FbxExporter::Create(manager, "");
        const int binary = manager->GetIOPluginRegistry()->GetNativeWriterFormat();
        if (!exporter->Initialize(outputPath.c_str(), binary, io)) {
            std::cerr << "Error creating output: " << exporter->GetStatus().GetErrorString() << "\n";
            exporter->Destroy();
            manager->Destroy();
            return 1;
        }
        if (!exporter->Export(scene)) {
            std::cerr << "Error exporting output: " << exporter->GetStatus().GetErrorString() << "\n";
            exporter->Destroy();
            manager->Destroy();
            return 1;
        }
        exporter->Destroy();

        int sdkMajor = 0, sdkMinor = 0, sdkRevision = 0;
        FbxManager::GetFileFormatVersion(sdkMajor, sdkMinor, sdkRevision);
        manager->Destroy();

        std::cout << "{\"input\":\"" << Escape(inputPath) << "\",\"inputVersion\":\"" << inputVersion
                  << "\",\"output\":\"" << Escape(outputPath) << "\",\"outputVersion\":\""
                  << Version(sdkMajor, sdkMinor, sdkRevision) << "\",\"format\":\"binary\"}\n";
        return 0;
    }
};
