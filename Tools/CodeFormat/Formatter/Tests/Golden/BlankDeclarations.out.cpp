namespace render
{
	void Alpha(int a);

	void Beta(int b);

	// Gamma has a comment.
	void Gamma(int c) const;

	[[nodiscard]] bool Delta() noexcept;

	int m_Value;
	void AfterData(int x);

	void AfterDataToo(int x);

	using Callback = void (*)(int);
	void AfterAlias();

	void Define(int x)
	{
		x += 1;
	}
	void AfterBody();

	void AfterBodyToo();

	struct Widget
	{
	public:
		Widget();

		~Widget();

		Widget(const Widget&) = delete;

		virtual void Draw() = 0;
		static constexpr int COUNT = f(3);
		explicit Widget(int size);
		std::function<void(int)> m_Callback;
		bool operator==(const Widget& other) const;

		bool operator!=(const Widget& other) const;
	};

#if defined(X)
	void Guarded();
#endif
	void AfterGuard();

	PROFILE_ZONE(name);
	PROFILE_FRAME();
} // namespace render
