using {{Pascal}};
using Xunit;

public class GreeterTests
{
    [Fact]
    public void Greets() => Assert.Equal("Hello, Ada!", Greeter.Greet("Ada"));
}
