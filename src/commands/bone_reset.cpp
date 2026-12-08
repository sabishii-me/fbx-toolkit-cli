#include "command.h"
#include <fbxsdk.h>
#include <iostream>
#include <filesystem>
#include <sstream>
#include <iomanip>
#include <chrono>

namespace fs = std::filesystem;

class BoneResetCommand : public Command {
private:
    bool fixedRightHandThumb1 = false;
    bool fixedLeftHandThumb1 = false;
    bool fixedHips = false;
    bool legacyMode = false;

    std::string GetTimestamp() {
        auto now = std::chrono::system_clock::now();
        auto time = std::chrono::system_clock::to_time_t(now);

        struct tm timeInfo;
#ifdef _WIN32
        localtime_s(&timeInfo, &time);
#else
        localtime_r(&time, &timeInfo);
#endif

        std::stringstream ss;
        ss << std::put_time(&timeInfo, "%Y-%m-%d_%H-%M-%S");
        return ss.str();
    }

    // Writes one key per component at startTime. Creates the curve if asked to.
    static void KeyVector(FbxPropertyT<FbxDouble3>& prop, FbxAnimLayer* animLayer,
                          const FbxTime& startTime, const FbxDouble3& value, bool create) {
        const char* comps[3] = { FBXSDK_CURVENODE_COMPONENT_X,
                                 FBXSDK_CURVENODE_COMPONENT_Y,
                                 FBXSDK_CURVENODE_COMPONENT_Z };
        for (int c = 0; c < 3; ++c) {
            FbxAnimCurve* curve = prop.GetCurve(animLayer, comps[c], create);
            if (!curve) continue;
            curve->KeyModifyBegin();
            FbxAnimCurveKey key;
            key.Set(startTime, (float)value[c]);
            curve->KeyAdd(startTime, key);
            curve->KeyModifyEnd();
        }
    }

    // Default mode: frame 0 becomes the skeleton definition pose.
    //
    // Motive (and most mocap exporters) store the skeleton definition in the
    // static Lcl Translation / Lcl Rotation of each Model node, while the
    // animation curves hold the actor's motion. Frame 0 of a Motive take is the
    // actor, not a T-pose, so Unity's "Create From This Model" would build the
    // Avatar from whatever the actor was doing. We key frame 0 with the static
    // (definition) values for every bone, including the full Hips translation
    // (so hip height is the real definition height, not the actor's frame-0
    // height), and we leave the static values untouched so the file stays
    // consistent and the tool is idempotent.
    void ResetToDefinition(FbxNode* node, FbxAnimLayer* animLayer, FbxTime& startTime) {
        if (!node) return;

        if (node != node->GetScene()->GetRootNode()) {
            // Read the static (definition) values before anything else.
            FbxDouble3 defR = node->LclRotation.Get();
            FbxDouble3 defT = node->LclTranslation.Get();

            // Rotation: always key (create the curve if missing) to pin frame 0.
            KeyVector(node->LclRotation, animLayer, startTime, defR, true);

            // Translation: key only where it is animated, except Hips, which
            // must always carry the definition height at frame 0.
            bool isHips = strcmp(node->GetName(), "Hips") == 0;
            KeyVector(node->LclTranslation, animLayer, startTime, defT, isHips);

            if (isHips) {
                fixedHips = true;
                printf("  Hips definition T = (%.3f, %.3f, %.3f)\n", defT[0], defT[1], defT[2]);
            }
        }

        for (int i = 0; i < node->GetChildCount(); ++i) {
            ResetToDefinition(node->GetChild(i), animLayer, startTime);
        }
    }

    // Legacy mode (--legacy): the original behaviour. Zero rotations, fixed
    // thumbs, Hips X/Z = 0 with the actor's frame-0 height. Overwrites the static
    // values, so running it twice is not idempotent.
    void ResetBoneRotations(FbxNode* node, FbxAnimLayer* animLayer, FbxTime& startTime) {
        if (!node) return;

        FbxVector4 resetRotationValue = FbxVector4(0.0, 0.0, 0.0);

        FbxAnimEvaluator* evaluator = node->GetScene()->GetAnimationEvaluator();
        FbxAMatrix localTransform = evaluator->GetNodeLocalTransform(node, startTime);
        localTransform.SetR(resetRotationValue);

        if(strcmp(node->GetName(),"RightHandThumb1") == 0) {
            fixedRightHandThumb1 = true;
            resetRotationValue = FbxVector4(45.0, 45.0, 0.0);
        } else if (strcmp(node->GetName(),"LeftHandThumb1") == 0) {
            fixedLeftHandThumb1 = true;
            resetRotationValue = FbxVector4(45.0, -45.0, 0.0);
        }
        node->LclRotation = resetRotationValue;
        KeyVector(node->LclRotation, animLayer, startTime, node->LclRotation.Get(), true);

        if(strcmp(node->GetName(), "Hips") == 0) {
            FbxVector4 localT = localTransform.GetT();
            localT[0] = 0.0;
            localT[2] = 0.0;
            localTransform.SetT(localT);
            node->LclTranslation = localT;

            const char* xz[2] = { FBXSDK_CURVENODE_COMPONENT_X, FBXSDK_CURVENODE_COMPONENT_Z };
            for (int c = 0; c < 2; ++c) {
                FbxAnimCurve* curve = node->LclTranslation.GetCurve(animLayer, xz[c], true);
                if (curve) {
                    curve->KeyModifyBegin();
                    FbxAnimCurveKey key;
                    key.Set(startTime, 0.0f);
                    curve->KeyAdd(startTime, key);
                    curve->KeyModifyEnd();
                }
            }
            fixedHips = true;
        }

        for (int i = 0; i < node->GetChildCount(); ++i) {
            ResetBoneRotations(node->GetChild(i), animLayer, startTime);
        }
    }

    bool ProcessFBX(const std::string& filePath) {
        fixedRightHandThumb1 = false;
        fixedLeftHandThumb1 = false;
        fixedHips = false;

        FbxManager* sdkManager = FbxManager::Create();
        FbxIOSettings* ioSettings = FbxIOSettings::Create(sdkManager, IOSROOT);
        sdkManager->SetIOSettings(ioSettings);

        FbxImporter* importer = FbxImporter::Create(sdkManager, "");
        if (!importer->Initialize(filePath.c_str(), -1, sdkManager->GetIOSettings())) {
            printf("Failed to initialize importer for file: %s\n", filePath.c_str());
            sdkManager->Destroy();
            return false;
        }

        FbxScene* scene = FbxScene::Create(sdkManager, "Scene");
        importer->Import(scene);
        importer->Destroy();

        FbxTime startTime;
        FbxAnimStack* animStack = nullptr;
        FbxAnimLayer* animLayer = nullptr;

        int animStackCount = scene->GetSrcObjectCount<FbxAnimStack>();
        for (int i = 0; i < animStackCount; ++i) {
            animStack = FbxCast<FbxAnimStack>(scene->GetSrcObject<FbxAnimStack>(i));
            scene->SetCurrentAnimationStack(animStack);

            animLayer = animStack->GetMember<FbxAnimLayer>();
            if (!animLayer) continue;

            startTime = animStack->GetLocalTimeSpan().GetStart();
            if (legacyMode)
                ResetBoneRotations(scene->GetRootNode(), animLayer, startTime);
            else
                ResetToDefinition(scene->GetRootNode(), animLayer, startTime);
        }

        FbxExporter* exporter = FbxExporter::Create(sdkManager, "");
        if (!exporter->Initialize(filePath.c_str(), -1, sdkManager->GetIOSettings())) {
            printf("Failed to initialize exporter for file:  %s\n", filePath.c_str());
            sdkManager->Destroy();
            return false;
        }

        bool thumbsOk = !legacyMode || (fixedLeftHandThumb1 && fixedRightHandThumb1);
        if (!fixedHips || !thumbsOk || !exporter->Export(scene)) {
            printf("Failed to fix file:  %s\n", filePath.c_str());
        } else {
            printf("Finished to fix file:  %s\n", filePath.c_str());
        }

        exporter->Destroy();
        sdkManager->Destroy();
        return true;
    }

    void ProcessDirectory(const std::string& dirPath) {
        for (const auto& entry : fs::directory_iterator(dirPath)) {
            if (entry.path().extension() == ".fbx") {
                std::cout << "Processing: " << entry.path().string() << std::endl;
                if (!ProcessFBX(entry.path().string())) {
                    std::cerr << "Failed to process: " << entry.path().string() << std::endl;
                }
            }
        }
    }

public:
    const char* GetName() const override {
        return "bone-reset";
    }

    const char* GetDescription() const override {
        return "Key frame 0 with the skeleton definition pose (static Lcl values), for Humanoid avatar creation. --legacy restores the old zero-rotation reset";
    }

    const char* GetUsage() const override {
        return "bone-reset [--legacy] <file_or_directory>";
    }

    int Execute(const std::vector<std::string>& args) override {
        std::vector<std::string> positional;
        for (const auto& a : args) {
            if (a == "--legacy") legacyMode = true;
            else positional.push_back(a);
        }
        if (positional.empty()) {
            std::cerr << "Usage: " << GetUsage() << std::endl;
            return -1;
        }

        std::string targetPath = positional[0];
        std::string timestamp = GetTimestamp();

        fs::path reportPath;
        if (fs::is_directory(targetPath)) {
            reportPath = fs::path(targetPath) / ("report_" + timestamp + ".txt");
        } else if (fs::is_regular_file(targetPath)) {
            reportPath = fs::path(targetPath).parent_path() / ("report_" + timestamp + ".txt");
        } else {
            std::cerr << "Invalid input. Provide either a directory containing FBX files or a single FBX file." << std::endl;
            return -1;
        }

        FILE* reportFile = nullptr;
#ifdef _WIN32
        errno_t err = freopen_s(&reportFile, reportPath.string().c_str(), "w", stdout);
        if (err != 0) {
            printf("Failed to open report file at %s.\n", reportPath.string().c_str());
            return -1;
        }
#else
        reportFile = freopen(reportPath.string().c_str(), "w", stdout);
        if (!reportFile) {
            printf("Failed to open report file at %s.\n", reportPath.string().c_str());
            return -1;
        }
#endif

        if (fs::is_directory(targetPath)) {
            ProcessDirectory(targetPath);
        } else if (fs::is_regular_file(targetPath) && targetPath.substr(targetPath.find_last_of(".") + 1) == "fbx") {
            std::cout << "Processing single file: " << targetPath << std::endl;
            if (!ProcessFBX(targetPath)) {
                std::cerr << "Failed to process file: " << targetPath << std::endl;
            }
        }

        fclose(reportFile);
#ifdef _WIN32
        freopen_s(&reportFile, "CON", "w", stdout);
#else
        freopen("/dev/tty", "w", stdout);
#endif
        return 0;
    }
};

