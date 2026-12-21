#pragma once
#include "Struct.hpp"


#include <cstdint>
#include <string>
#include <memory>
#include <optional>
#include <set>

#include <Codegen/AST/Enum.hpp>
#include <Codegen/AST/Node.hpp>

namespace EmbeddedShader::Ast
{
	struct DefineLocalVariate;
	class Value;
	struct Node
	{
		friend class Parser;
	    std::string generate();
		virtual ~Node() = default;
		virtual std::string parse();
	    virtual void collectVariateReference() {}
		static const std::vector<std::shared_ptr<Value>>& accessAll(const std::vector<std::shared_ptr<Value>>& values,AccessPermissions permissions);
	};

	class Type : public Node
	{
	public:
		virtual void access(AccessPermissions permissions);
	};

	struct NameType : Type
	{
		std::string name;
		std::string parse() override;
	};

    struct PushConstantType : NameType
    {
        std::string parse() override;
    };

    struct StageType : Type
    {
        std::string suffix;
        std::string prefix;
        std::string parse() override;
    };

    struct Variate;
	class Value : public Node
	{
	public:
		std::shared_ptr<Type> type;
		virtual void access(AccessPermissions permissions);
		virtual std::string accessPath();
	    virtual const Variate *getRootVariate() const { return nullptr; }
	    virtual AccessPermissions getAccessPermissions() const { return AccessPermissions::None; }
	};

	struct Variate : Value, std::enable_shared_from_this<Variate>
	{
		std::string name;
		std::string parse() override;
	    void collectVariateReference() override;
		std::string accessPath() override;
	    const Variate *getRootVariate()const override;
	};

	struct LocalVariate : Variate
	{
        AccessPermissions permissions = AccessPermissions::None;
	    void access(AccessPermissions permissions) override;
	    AccessPermissions getAccessPermissions() const override;
	};

	struct BasicType : NameType
	{

	};

	struct VecType : NameType
	{
	};

	struct BasicValue : Value
	{
		std::string value;
		std::string parse() override;
	};

	struct VecValue : Value
	{
		std::vector<std::shared_ptr<Value>> values;
		std::string parse() override;
	};

	struct Statement : Node
	{
		virtual void resetAccessPermissions() {}
	};

	struct DefineLocalVariate : Statement
	{
		std::shared_ptr<LocalVariate> localVariate;
		std::shared_ptr<Value> value;
		std::string parse() override;
	};

	struct BinaryOperator : Value
	{
		std::shared_ptr<Value> value1;
		std::shared_ptr<Value> value2;
		std::string operatorType;
        void access(AccessPermissions permissions) override;
		std::string parse() override;
	};

	struct Assign : Statement
    {
        std::shared_ptr<Value> leftValue;
        std::shared_ptr<Value> rightValue;
		std::string parse() override;
    };

	struct InputVariate : Variate
	{
		size_t location = 0;
		std::string parse() override;
	    const Variate* getRootVariate() const override;
	    void access(AccessPermissions permissions) override;
	};

	struct DefineInputVariate : Statement
    {
		std::shared_ptr<InputVariate> variate;
		std::string parse() override;
    };

	struct MemberAccess : Value
	{
		std::shared_ptr<Value> value;
		std::string memberName;
		std::string parse() override;
		void access(AccessPermissions permissions) override;
		std::string accessPath() override;
	    const Variate *getRootVariate()const override;
	};

	struct OutputVariate : Variate
	{
		size_t location = 0;
		std::string parse() override;
	    const Variate* getRootVariate() const override;
	    void access(AccessPermissions permissions) override;
	};

	struct DefineOutputVariate : Statement
	{
		std::shared_ptr<OutputVariate> variate;
		std::string parse() override;
	};

	struct IfStatement : Statement
    {
	    size_t index = 0;
        std::shared_ptr<Value> condition;
        std::vector<std::shared_ptr<Statement>> statements;
	    std::optional<std::function<bool()>> conditionDetector;
	    BranchInfo branchInfo;
	    std::string importPart;
	    bool hasElse = false;
        std::string parse() override;
    };

	struct ElseStatement : Statement
	{
	    std::shared_ptr<IfStatement> followIf;
		std::vector<std::shared_ptr<Statement>> statements;
		std::string parse() override;
	};

	struct WhileStatement : Statement
	{
		std::shared_ptr<Value> condition;
		std::vector<std::shared_ptr<Statement>> statements;
		std::string parse() override;
	};

    struct StringStatement : Statement
    {
        std::string content;
        std::string parse() override;
    };

	//StructuredBuffer or RWStructuredBuffer
	struct UniversalArray : Variate
	{
		//Variate::type 将被解释为元素类型

		AccessPermissions permissions = AccessPermissions::None;
	    AccessPermissions getAccessPermissions() const override;
		void access(AccessPermissions permissions) override;
		std::string parse() override;
	    const Variate* getRootVariate() const override;

		// 指回 C++ 侧 ArrayProxy 的 boundResource_(HardwareBuffer*),
		// 供 auto-bind 在 record 时读当前绑定的 buffer。与 UniversalTexture 同构。
		void** boundResourceRef = nullptr;

		size_t dirtyVersion = 1;
	};

	struct ElementValue : Value
	{
		std::shared_ptr<Value> array;
	    std::shared_ptr<Value> index;
		void access(AccessPermissions permissions) override;
	    const Variate *getRootVariate()const override;
	    std::string parse() override;
	};

	struct DefineUniversalArray : Statement
	{
		std::shared_ptr<UniversalArray> array;
		std::string parse() override;
		void resetAccessPermissions() override;
	};

	struct UniformVariate : Variate
	{
		AccessPermissions permissions = AccessPermissions::None;
	    AccessPermissions getAccessPermissions() const override;
		bool pushConstant = false;
		const void* boundValueRef = nullptr;
		uint32_t boundValueSize = 0;
	    size_t dirtyVersion = 0;
		std::string parse() override;
		void access(AccessPermissions permissions) override;
	    const Variate* getRootVariate() const override;
	};

	struct DefineUniformVariate : Statement
	{
		std::shared_ptr<UniformVariate> variate;
		std::string parse() override;
		void resetAccessPermissions() override;
	};

	struct AggregateType : NameType
	{
		AccessPermissions permissions = AccessPermissions::None;
		std::vector<std::shared_ptr<Variate>> members;
		static thread_local inline std::unordered_map<std::string,std::shared_ptr<AggregateType>> aggregateTypeMap;
		void access(AccessPermissions permissions) override;
	};

	struct DefineAggregateType : Statement
	{
		std::shared_ptr<AggregateType> aggregate;
		std::string parse() override;
		void resetAccessPermissions() override;
	};

	struct AggregateValue : Value
	{
		std::string value;
		std::string parse() override;
	};

    //RWTexture2D/Texture2D/RWTextureCube/TextureCube
    struct UniversalTexture : Variate
    {
        //Variate::type 将被解释为元素类型

        AccessPermissions permissions = AccessPermissions::None;
        AccessPermissions getAccessPermissions() const override;
        void access(AccessPermissions permissions) override;
        std::string parse() override;

        // Back-pointer to the C++ proxy's boundResource_ (void*).
        // Used by auto-bind to read the current resource at dispatch time.
        void** boundResourceRef = nullptr;
        bool indexed = false;

        size_t dirtyVersion = 1;

        // Render target location assigned by Texture2DProxy::operator().
        // -1 means this texture is NOT used as a render target output.
        int32_t renderTargetLocation = -1;
        const Variate* getRootVariate() const override;
    };

    struct DefineUniversalTexture : Statement
    {
        std::shared_ptr<UniversalTexture> texture;
        std::string parse() override;
        void resetAccessPermissions() override;
    };

	struct MatType : NameType
	{

	};

	struct MatValue : Value
	{
		std::string value;
		std::string parse() override;
	};

	struct UnaryOperator : Value
	{
		std::shared_ptr<Value> value;
		std::string operatorType;
		bool isPrefix = true;
		std::string parse() override;
	};

	struct UniversalStatement : Statement
	{
		std::shared_ptr<Node> node;
		std::string parse() override;
	};

	struct ArrayType : Type
	{
		AccessPermissions permissions = AccessPermissions::None;
		std::shared_ptr<Type> elementType;
		std::string parse() override;
		void access(AccessPermissions permissions) override;
	};

	struct TextureType : Type
	{
		std::shared_ptr<Type> texelType;
		std::string name = "Texture2D";
		std::string parse() override;
	};

	struct CallFunc : Value
	{
		std::string funcName;
		std::vector<std::shared_ptr<Value>> args;
		std::string parse() override;
	};

	struct SamplerType : NameType
	{
		std::string parse() override;
	};

	struct FunctionDeclaration : Statement
	{
		std::string funcName;
		std::string returnType;
	        std::vector<std::pair<std::string,std::string>> args;
		std::string parse() override;
	};
}
