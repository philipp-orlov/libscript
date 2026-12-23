// @jsx: preserve
declare namespace JSX { interface IntrinsicElements { "a:b": { "c:d"?: 1; e?: 2 }; "my-el": { "some-prop": number } } }
<a:b c:d={1} />; <a:b c:d="x" />;
<a:b f:g="x" />;
<my-el some-prop={1} />; <my-el some-prop="1" />;
<my-el other-prop={1} />; <my-other />;
<x:y />;
